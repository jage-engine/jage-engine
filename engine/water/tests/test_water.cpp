// Water and ocean (manual 37): the sampler, its divergence, the weather's sea, buoyancy and the open-sea scene; one test per acceptance line.
#include <algorithm>
#include <atomic>
#include <memory>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "coast.hpp"
#include "phase.hpp"
#include "flow_asset.hpp"
#include "water_asset.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/lake.hpp"
#include "jage/water/water.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/river_current.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"

namespace wa = jage::water;
namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {
std::uint64_t grid_hash(const wa::Sampler& s) {
    std::uint64_t h = 0;
    for (int t = 0; t < 4; ++t) {
        const std::vector<double> ph = s.phase(1.5 + 2.25 * t);
        for (int i = 0; i < 16; ++i) {
            const wa::OceanSample o = s.sample(ph, -300.0 + 41.5 * i, 120.25 - 17.0 * i);
            h = jage::core::xxh64(&o, sizeof o, h);
        }
    }
    return h;
}
}  // namespace

// Acceptance: height, normal and velocity at a point and time are the same bits with 1 and 4 workers, pinned so CI holds Linux
// x86-64 and Windows to macOS arm64; the velocity is the time derivative of the displacement.
JAGE_TEST(sampler, the_same_bits_on_every_worker_count_and_platform) {
    const wa::SeaState s = wa::sea_state(wa::Ocean{});
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(1);
    const wa::Sampler one(s);
    jage::jobs::stop();
    jage::jobs::start(4);
    const wa::Sampler four(s);
    const std::uint64_t h1 = grid_hash(one), h4 = grid_hash(four);
    std::printf("sampler hash %016llx modes %u hs %.3f m\n", static_cast<unsigned long long>(h1), one.mode_count(), static_cast<double>(one.significant_wave_height()));
    JAGE_CHECK(h1 == h4);
    JAGE_CHECK(h1 == 0x9af26f1f2dcec0fcull);
    // without horizontal displacement a fixed point is a water particle: its height's time derivative is the vertical velocity
    wa::SeaState flat = s;
    flat.choppiness = 0;
    const wa::Sampler still(flat);
    const double dt = 1e-4;
    const wa::OceanSample a = still.sample(10, 20, 5.0 - dt), b = still.sample(10, 20, 5.0 + dt), c = still.sample(10, 20, 5.0);
    const double vy = static_cast<double>(b.height - a.height) / (2 * dt);
    std::printf("vertical velocity %.4f m/s, height derivative %.4f m/s\n", static_cast<double>(c.velocity.y), vy);
    JAGE_CHECK(std::fabs(vy - static_cast<double>(c.velocity.y)) < 0.01 + 0.01 * std::fabs(vy));
}

// Acceptance: at zero crossings of the height, bisected to the double's resolution, the float shows a sum in another order; 1 and 4 workers agree
JAGE_TEST(sampler, zero_crossings_are_the_same_bits_on_every_worker_count) {
    const wa::Sampler s(wa::sea_state(wa::Ocean{}));
    const std::vector<double> ph = s.phase(3.5);
    const auto height = [&](double x) { return s.sample(ph, x, 7.0).height; };
    std::vector<double> xs;
    for (double x = -200; x < 200 && xs.size() < 16; x += 0.5) {
        const bool below = height(x) < 0;
        if ((height(x + 0.5) < 0) == below) continue;
        double lo = x, hi = x + 0.5;
        for (int i = 0; i < 200; ++i) {
            const double mid = 0.5 * (lo + hi);
            if (mid == lo || mid == hi) break;
            ((height(mid) < 0) == below ? lo : hi) = mid;
        }
        xs.push_back(lo);
    }
    const auto bits = [&] {
        std::vector<std::uint32_t> out;
        for (const double x : xs) { const float h = height(x); std::uint32_t b = 0; std::memcpy(&b, &h, sizeof b); out.push_back(b); }
        return out;
    };
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(1);
    const std::vector<std::uint32_t> one = bits();
    jage::jobs::stop();
    jage::jobs::start(4);
    const std::vector<std::uint32_t> four = bits();
    float largest = 0;
    for (const double x : xs) largest = std::max(largest, std::fabs(height(x)));
    std::printf("%zu zero crossings along z = 7, the largest |height| there %.3g m\n", xs.size(), static_cast<double>(largest));
    JAGE_CHECK(xs.size() >= 8 && largest < 1e-9f);
    JAGE_CHECK(one == four);
}

// Bug: a position that is not finite (a body whose transform blew up) is NaN on every platform, not a sea height cast from it.
JAGE_TEST(not_finite, a_position_that_is_not_finite_samples_nan) {
    const wa::Sampler s(wa::sea_state(wa::Ocean{}));
    const std::vector<double> ph = s.phase(12.5);
    std::uint32_t nan = 0;
    for (const double bad : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
        for (const wa::OceanSample o : {s.sample(ph, bad, 3.0), s.sample(ph, 3.0, bad), s.sample(bad, bad, 12.5)})
            nan += std::isnan(o.height) && std::isnan(o.normal.y) && std::isnan(o.velocity.y) && std::isnan(o.displacement.x) ? 1u : 0u;
        const wa::Vec3 d = s.displacement(ph, bad, 3.0);
        nan += std::isnan(d.x) && std::isnan(d.y) && std::isnan(d.z) ? 1u : 0u;
    }
    JAGE_CHECK(nan == 12);
    JAGE_CHECK(std::isfinite(s.sample(ph, 3.0e3, -3.0e3).height));
}

// Bug: the phase cast its quadrant to an integer unchecked, so a time not finite was undefined; its sines are detmath's now
JAGE_TEST(not_finite, a_time_that_is_not_finite_gives_nan_terms_and_every_epoch_turns_as_detmath) {
    const wa::Sampler s(wa::sea_state(wa::Ocean{}));
    std::uint32_t differ = 0, total = 0;
    for (const double t : {12.5, 3.6e4, 1.0e6, 3.15e7}) {
        const std::vector<double> ph = s.phase(t);
        for (std::size_t i = 0; i < s.modes().size(); ++i) {
            const wa::Sampler::Mode& m = s.modes()[i];
            double sw = 0, cw = 0;
            jage::core::detmath::sincos(m.omega * t, sw, cw);
            const double ar = m.ar * cw - m.ai * sw, ai = m.ar * sw + m.ai * cw, br = m.br * cw + m.bi * sw, bi = m.bi * cw - m.br * sw;
            const double want[4] = {(ar + br) * m.weight, (ai + bi) * m.weight, -m.omega * (ai - bi) * m.weight, m.omega * (ar - br) * m.weight};
            ++total;
            differ += std::memcmp(want, &ph[i * 4], sizeof want) != 0 ? 1u : 0u;
        }
    }
    std::printf("%u of %u mode terms differ from detmath's turn\n", differ, total);
    JAGE_CHECK(total > 0 && differ == 0);
    std::uint32_t nan = 0;
    for (const double bad : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
        const std::vector<double> ph = s.phase(bad);
        nan += std::all_of(ph.begin(), ph.end(), [](double v) { return std::isnan(v); }) ? 1u : 0u;
        nan += std::isnan(s.sample(3.0, 4.0, bad).height) ? 1u : 0u;
    }
    JAGE_CHECK(nan == 6);
}

// Bug: the lanes of sample_many iterate the rest position from the phase, so a NaN phase reached the lattice cast unchecked
JAGE_TEST(not_finite, many_points_at_a_time_that_is_not_finite_sample_nan) {
    const wa::Sampler s(wa::sea_state(wa::Ocean{}));
    const std::vector<double> ph = s.phase(std::numeric_limits<double>::quiet_NaN());
    const double xs[5] = {3.0, -40.0, 120.5, 7.25, -0.5}, zs[5] = {4.0, 18.0, -60.0, 300.0, 0.5};
    wa::OceanSample out[5];
    s.sample_many(ph, xs, zs, out);
    std::uint32_t nan = 0;
    for (const wa::OceanSample& o : out) nan += std::isnan(o.height) && std::isnan(o.displacement.x) ? 1u : 0u;
    JAGE_CHECK(nan == 5);
}

// Bug: a finite position beyond the lattice's integer range cast to an integer undefined, so each machine read another texel
JAGE_TEST(not_finite, a_position_beyond_the_lattice_samples_the_same_on_every_machine) {
    const wa::Sampler s(wa::sea_state(wa::Ocean{}));
    const std::vector<double> ph = s.phase(12.5);
    const wa::OceanSample o = s.sample(ph, 1.0e300, -1.0e300);
    std::uint32_t bits[4] = {};
    std::memcpy(&bits[0], &o.height, 4);
    std::memcpy(&bits[1], &o.displacement.x, 4);
    std::memcpy(&bits[2], &o.displacement.z, 4);
    std::memcpy(&bits[3], &o.velocity.y, 4);
    std::printf("far sample: height %.6f bits %08x %08x %08x %08x\n", static_cast<double>(o.height), bits[0], bits[1], bits[2], bits[3]);
    JAGE_CHECK(std::isfinite(o.height) && std::isfinite(o.displacement.x) && std::isfinite(o.velocity.y));
    JAGE_CHECK(bits[0] == 0xbf1492a1u && bits[1] == 0xbf6f734cu && bits[2] == 0xbfd53306u && bits[3] == 0x3f988c5du);
}

// Bug: the coast ground clamped its sample index with std::clamp, which hands NaN through to the integer cast
JAGE_TEST(not_finite, a_ground_height_at_a_nan_position_is_nan) {
    const wa::CoastGround g{3, 2.0f, {0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f}};
    const float nan = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(std::isnan(wa::detail::ground_height(g, nan, 0.0f)) && std::isnan(wa::detail::ground_height(g, 0.0f, nan)));
    JAGE_CHECK(wa::detail::ground_height(g, 0.0f, 0.0f) == 4.0f);
    const float inf = std::numeric_limits<float>::infinity();
    JAGE_CHECK(wa::detail::ground_height(g, inf, 0.0f) == 5.0f && wa::detail::ground_height(g, -inf, 0.0f) == 3.0f);
}

namespace {
// The river-map game's sea (its Sea scene): Ocean Swell, seed 2026, following a Custom weather of 6 m/s towards 40 degrees
void boat_sea(e::World& w) {
    wa::link_water_components();
    jage::weather::link_weather_components();
    jage::weather::Weather& x = *w.get<jage::weather::Weather>(w.create<jage::weather::Weather>());
    x.preset = jage::weather::WeatherPreset::Custom;
    x.wind_speed = 6;
    x.wind_direction = 40;
    x.gustiness = 0.3f;
    x.cloud_coverage = 0.45f;
    x.fog_density = 0.0045f;
    wa::Ocean& o = *w.get<wa::Ocean>(w.create<Transform, wa::Ocean>());
    o.preset = wa::OceanPreset::Swell;
    o.seed = 2026;
    o.weather = wa::WeatherLink::Follow;
}
// the boat's six buoyancy points and its propeller in the hull's space, the hull at 3 m/s from (8, -120) turning 2 degrees a second
constexpr wa::Vec3 kBoatPoints[7] = {{-0.95f, -0.35f, -1.7f}, {0.95f, -0.35f, -1.7f}, {-0.95f, -0.35f, 0}, {0.95f, -0.35f, 0}, {-0.95f, -0.35f, 1.7f}, {0.95f, -0.35f, 1.7f}, {0, -0.4f, -2.4f}};
wa::Vec3 boat_point(std::uint64_t step, std::size_t i) {
    namespace dm = jage::core::detmath;
    const double t = static_cast<double>(step % 10800) / 60.0, yaw = t * 2.0 * 3.14159265358979 / 180.0, radius = 3.0 / (2.0 * 3.14159265358979 / 180.0);
    const double c = dm::cos(yaw), s = dm::sin(yaw);
    const wa::Vec3 l = kBoatPoints[i];
    return {static_cast<float>(8.0 + radius * (1.0 - c) + static_cast<double>(l.x) * c + static_cast<double>(l.z) * s), l.y,
            static_cast<float>(-120.0 + radius * s - static_cast<double>(l.x) * s + static_cast<double>(l.z) * c)};
}
double step_seconds(std::uint64_t step) {
    jage::sim::Clock clock;
    clock.base_hz = 60;
    return static_cast<double>(clock.elapsed_ns(step)) / static_cast<double>(jage::sim::kNanosecondsPerSecond);
}
// A sphere floats six hours in; a probe between water.buoyancy and physics.step recomputes its submerged share from sample_water at
// the step running: the steps it was partly under, 0 when one share differs from what apply_buoyancy wrote.
std::uint32_t floats_on_sample_water(e::World& w, wa::Vec3 start = {8, 0, -120}) {
    p::link_physics_components();
    struct Probe {
        e::Entity body;
        std::uint32_t partly = 0, differ = 0;
    } probe{w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>()};
    w.get<Transform>(probe.body)->position = start;
    w.get<p::RigidBody>(probe.body)->mass = 260;
    w.get<p::RigidBody>(probe.body)->allow_sleep = false;
    w.get<wa::Buoyant>(probe.body)->points.push_back(wa::BuoyancyPoint{{0, 0, 0}, 0.5f});
    {
        jage::sim::Simulation sim(w, 60);
        jage::sim::TimeState ts = sim.state();
        ts.step = 1296000;
        std::string error;
        JAGE_CHECK(sim.restore(ts, error));
        jage::sim::System s;
        s.name = "test.buoyancy_probe";
        s.subsystem = "water";
        s.group = jage::sim::Group::LateSimulation;
        s.order = -1050;
        s.user = &probe;
        s.main = [](e::World& world, const jage::sim::Tick& tick, void* user) {
            Probe& pr = *static_cast<Probe*>(user);
            if (!p::body_state(world, pr.body).exists) return;  // buoyancy acts from the step after physics made the body
            const wa::Vec3 at = world.get_read<Transform>(pr.body)->position;
            wa::SurfaceSample ss;
            if (!wa::sample_water(world, at, tick.step, 60, ss)) { ++pr.differ; return; }
            // apply_buoyancy's sphere cap, in its order of operations
            const double r = 0.5, pi = 3.14159265358979323846, full = 4.0 / 3.0 * pi * r * r * r;
            const double h = std::clamp(static_cast<double>(ss.height - at.y) + r, 0.0, 2.0 * r);
            const float share = static_cast<float>(pi * h * h * (3.0 * r - h) / 3.0) / static_cast<float>(full);
            pr.differ += share == world.get_read<wa::Buoyant>(pr.body)->submerged ? 0u : 1u;
            pr.partly += share > 0 && share < 1 ? 1u : 0u;
        };
        JAGE_CHECK(sim.add(std::move(s), &error) != jage::sim::kNoSystem);
        (void)sim.run(120);
    }
    p::release(w);
    std::printf("buoyancy probe: %u steps partly under, %u differ\n", probe.partly, probe.differ);
    return probe.differ == 0 ? probe.partly : 0;
}
}  // namespace

// Acceptance (the river-map game's sea): the boat's seven points answer the same bits with 1 and 4 workers and on every platform, from session start
// and six hours in, and sample_water gives buoyancy's bits; the open sea answers everywhere within 3 km.
JAGE_TEST(boat_points, the_same_bits_everywhere_and_no_bounds) {
    e::World w;
    boat_sea(w);
    const wa::SeaState st = wa::ocean_at(w, 0, 60).state;
    std::uint64_t h[2] = {0, 0};
    for (int run = 0; run < 2; ++run) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(run == 0 ? 1u : 4u);
        const wa::Sampler s(st);
        for (const std::uint64_t start : {std::uint64_t{0}, std::uint64_t{1296000}}) {
            for (std::uint64_t k = 0; k < 600; k += 10) {
                const std::vector<double> ph = s.phase(step_seconds(start + k));
                for (std::size_t i = 0; i < 7; ++i) {
                    const wa::Vec3 p = boat_point(start + k, i);
                    const wa::OceanSample o = s.sample(ph, static_cast<double>(p.x), static_cast<double>(p.z));
                    h[run] = jage::core::xxh64(&o, sizeof o, h[run]);
                }
            }
        }
    }
    std::printf("boat points hash %016llx modes %u hs %.3f m\n", static_cast<unsigned long long>(h[0]), wa::sampler_for(st)->mode_count(), static_cast<double>(wa::sampler_for(st)->significant_wave_height()));
    JAGE_CHECK(h[0] == h[1]);
    JAGE_CHECK(h[0] == 0x5fe8ce9d42001848ull);
    // the propeller's call is the buoyancy points' sampler at the clock's seconds (a step that is not a whole second)
    const wa::Vec3 prop = boat_point(1296301, 6);
    wa::SurfaceSample ss;
    JAGE_CHECK(wa::sample_water(w, prop, 1296301, 60, ss));
    JAGE_CHECK(ss.height == wa::Sampler(st).sample(static_cast<double>(prop.x), static_cast<double>(prop.z), step_seconds(1296301)).height);
    JAGE_CHECK(floats_on_sample_water(w) >= 100);
    for (const float x : {-3000.0f, 0.0f, 3000.0f})
        for (const float z : {-3000.0f, 0.0f, 3000.0f}) JAGE_CHECK(wa::sample_water(w, {x, 0, z}, 600, 60, ss));
}

namespace {
// a rough edge: an edge zone of 14 m/s over x 100 to 500 (blend 60 m) across the boat's circle (x 8 to 180)
e::Entity edge_zone(e::World& w) {
    const e::Entity z = w.create<Transform, jage::weather::WeatherZone>();
    w.get<Transform>(z)->position = {300, 0, -120};
    jage::weather::WeatherZone& zone = *w.get<jage::weather::WeatherZone>(z);
    zone.preset = jage::weather::WeatherPreset::Custom;
    zone.size = {400, 200, 2000};
    zone.blend = 60;
    zone.wind_speed = 14;
    zone.wind_direction = 40;
    zone.gustiness = 0.3f;
    zone.cloud_coverage = 0.45f;
    zone.fog_density = 0.0045f;
    return z;
}
}  // namespace

// Acceptance (manual 37, "The sea in weather zones"): a zone's wind is its own sea, its bits inside, the world's outside, no step across
// the blend; the boat's points across it pinned with one and four workers; buoyancy in the blend reads sample_water.
JAGE_TEST(zone_sea, the_sea_follows_the_zones_wind_and_blends_at_the_border) {
    e::World w;
    boat_sea(w);
    const e::Entity zone = edge_zone(w);
    const wa::OceanBinding b = wa::ocean_at(w, 0, 60);
    JAGE_CHECK(b.seas.size() == 2 && b.zone_sea.size() == 1 && b.zone_sea[0] == 1 && b.samplers.size() == 2);
    const float hs_world = b.samplers[0]->significant_wave_height(), hs_zone = b.samplers[1]->significant_wave_height();
    std::printf("hs outside %.2f m, in the zone %.2f m (14 m/s)\n", static_cast<double>(hs_world), static_cast<double>(hs_zone));
    JAGE_CHECK(b.seas[0] == wa::ocean_at(w, 0, 60).state && b.seas[1].wind_speed == 14 && hs_zone > 3 * hs_world);
    // deep inside the zone its own sea's bits, outside the world's
    const double t = step_seconds(1296301);
    wa::SurfaceSample ss;
    JAGE_CHECK(wa::sample_water(w, {250, 0, -120}, 1296301, 60, ss) && ss.height == wa::Sampler(b.seas[1]).sample(250, -120, t).height);
    JAGE_CHECK(wa::sample_water(w, {60, 0, -120}, 1296301, 60, ss) && ss.height == wa::Sampler(b.seas[0]).sample(60, -120, t).height);
    // across the blend width (x 100 to 160) no step: the largest change between neighbouring points halves with their spacing (a step
    // would keep its size), and stays near what either sea alone changes over 5 cm
    const std::vector<std::shared_ptr<const std::vector<double>>> ph = wa::sea_phases(b, t);
    const auto largest_change = [&](double dx, std::uint32_t sea) {
        double worst = 0;
        float last = 0;
        for (int i = 0; i <= static_cast<int>(80.0 / dx); ++i) {
            const double x = 90.0 + dx * i;
            const float h = sea == 2 ? wa::sample_sea(b, ph, x, -120).height : b.samplers[sea]->sample(*ph[sea], x, -120).height;
            if (i > 0) worst = std::max(worst, static_cast<double>(std::fabs(h - last)));
            last = h;
        }
        return worst;
    };
    const double worst = largest_change(0.05, 2), half = largest_change(0.025, 2), alone = std::max(largest_change(0.05, 0), largest_change(0.05, 1));
    std::printf("across the border: the largest change over 5 cm %.4f m, over 2.5 cm %.4f m, in either sea alone over 5 cm %.4f m\n", worst, half, alone);
    JAGE_CHECK(half < 0.6 * worst && worst < 1.5 * alone);
    // the boat's seven points around its circle across the border, from session start and six hours in: one hash, pinned
    std::uint64_t h[2] = {0, 0};
    std::uint32_t inside = 0, across = 0;
    for (int run = 0; run < 2; ++run) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(run == 0 ? 1u : 4u);
        for (const std::uint64_t start : {std::uint64_t{0}, std::uint64_t{1296000}}) {
            for (std::uint64_t k = 0; k < 10800; k += 60) {
                const wa::OceanBinding at = wa::ocean_at(w, start + k, 60);
                const std::vector<std::shared_ptr<const std::vector<double>>> phases = wa::sea_phases(at, step_seconds(start + k));
                for (std::size_t i = 0; i < 7; ++i) {
                    const wa::Vec3 p = boat_point(start + k, i);
                    const wa::OceanSample o = wa::sample_sea(at, phases, static_cast<double>(p.x), static_cast<double>(p.z));
                    h[run] = jage::core::xxh64(&o, sizeof o, h[run]);
                    if (run == 0) {
                        const double c = jage::weather::zone_weight(at.zones[0], static_cast<double>(p.x), 0, static_cast<double>(p.z));
                        inside += c >= 1.0 ? 1u : 0u;
                        across += c > 0 && c < 1 ? 1u : 0u;
                    }
                }
            }
        }
    }
    jage::jobs::stop();
    std::printf("boat points across the zone's border: hash %016llx, %u in the blend, %u inside\n", static_cast<unsigned long long>(h[0]), across, inside);
    JAGE_CHECK(h[0] == h[1] && h[0] == 0xc46df039ff5ecde6ull && across >= 200 && inside >= 200);
    // a sphere floating in the blend, in the rougher sea partly under at fewer steps: apply_buoyancy's submerged share is sample_water's
    // at every step
    JAGE_CHECK(floats_on_sample_water(w, {130, 0, -120}) >= 40);
    // a zone in the world's wind is the world's sea: no second sea
    w.get<jage::weather::WeatherZone>(zone)->wind_speed = 6;
    JAGE_CHECK(wa::ocean_at(w, 0, 60).seas.size() == 1);
}

namespace {
std::uint32_t g_sea_warnings = 0;
void count_sea_warnings(const jage::core::Diagnostic& d, void*) {
    if (d.severity == jage::core::Severity::Warning && d.subsystem == "water" && d.message.find("16 a world holds") != std::string_view::npos) ++g_sea_warnings;
}
}  // namespace

// Bug: a world holds 16 sea states, its own and its zones'; a 17th reads the world's sea and the world says so once, never folding
// it silently.
JAGE_TEST(sea_limit, a_seventeenth_sea_reads_the_worlds_and_is_said_once) {
    jage::core::set_diagnostic_sink(&count_sea_warnings, nullptr);
    e::World w;
    boat_sea(w);
    std::vector<e::Entity> zones;
    for (int i = 0; i < 16; ++i) {
        zones.push_back(edge_zone(w));
        w.get<Transform>(zones.back())->position = {300.0f + 3000.0f * static_cast<float>(i), 0, -120};
        w.get<jage::weather::WeatherZone>(zones.back())->wind_speed = 7.0f + static_cast<float>(i);
    }
    const wa::OceanBinding b = wa::ocean_at(w, 0, 60);
    std::printf("16 zones of 7 to 22 m/s over a 6 m/s world: %zu seas, the last zone reads sea %u, %u warning(s)\n", b.seas.size(), b.zone_sea.back(), g_sea_warnings);
    JAGE_CHECK(b.seas.size() == wa::kMaxSeas && b.zone_sea.size() == 16 && b.zone_sea[14] == 15 && b.zone_sea[15] == 0 && g_sea_warnings == 1);
    // the zone over the limit samples the world's sea, said once a world
    wa::SurfaceSample ss;
    JAGE_CHECK(wa::sample_water(w, {300.0f + 3000.0f * 15.0f, 0, -120}, 600, 60, ss) && ss.height == wa::Sampler(b.seas[0]).sample(300.0 + 3000.0 * 15.0, -120, step_seconds(600)).height);
    (void)wa::ocean_at(w, 60, 60);
    JAGE_CHECK(g_sea_warnings == 1);
    // a zone sharing another's wind adds no sea; a new world says it again
    w.get<jage::weather::WeatherZone>(zones.back())->wind_speed = 7;
    JAGE_CHECK(wa::ocean_at(w, 0, 60).seas.size() == wa::kMaxSeas && wa::ocean_at(w, 0, 60).zone_sea.back() == 1 && g_sea_warnings == 1);
    e::World again;
    boat_sea(again);
    for (int i = 0; i < 16; ++i) again.get<jage::weather::WeatherZone>(edge_zone(again))->wind_speed = 7.0f + static_cast<float>(i);
    (void)wa::ocean_at(again, 0, 60);
    JAGE_CHECK(g_sea_warnings == 2);
    jage::core::set_diagnostic_sink(nullptr, nullptr);
}

// Acceptance: the band-limited sea (what the sampler sums and the GPU displaces by) stays within 7 percent of the significant wave height
// (RMS) of the full spectrum.
JAGE_TEST(divergence, the_sampler_tracks_the_rendered_sea) {
    for (const wa::OceanPreset preset : {wa::OceanPreset::Calm, wa::OceanPreset::Swell, wa::OceanPreset::Storm}) {
        wa::Ocean o;
        o.preset = preset;
        const wa::Divergence d = wa::measure_divergence(wa::sea_state(o), 48, 4);
        std::printf("preset %u: rms %.3f m max %.3f m hs %.3f m (%.1f%%) modes %u of %u, %.2f us a sample\n", static_cast<unsigned>(preset), d.rms, d.max, d.hs, 100.0 * d.rms / d.hs, d.modes, d.full_modes, d.sample_us);
        JAGE_CHECK(d.rms <= 0.07 * d.hs || d.rms < 0.2);
    }
}

// Bug: the sampler cache, full at 32, dropped the smallest fingerprint, a sea in use among them; the least recently used goes now
JAGE_TEST(sampler_cache, a_sea_in_use_stays_while_new_seas_come) {
    std::vector<wa::SeaState> seas;
    for (int i = 0; i < 41; ++i) {
        wa::SeaState s = wa::sea_state(wa::Ocean{});
        s.wind_speed = 5.0f + 0.125f * static_cast<float>(i);
        seas.push_back(s);
    }
    // the sea in use: the smallest fingerprint, the one the old rule dropped first
    std::size_t hot = 0;
    for (std::size_t i = 1; i < seas.size(); ++i) if (wa::fingerprint(seas[i]) < wa::fingerprint(seas[hot])) hot = i;
    const std::shared_ptr<const wa::Sampler> first = wa::sampler_for(seas[hot]);
    const std::uint64_t before = wa::sampler_builds();
    std::uint32_t others = 0, kept = 0;
    for (std::size_t i = 0; i < seas.size(); ++i) {
        if (i == hot) continue;
        (void)wa::sampler_for(seas[i]);
        ++others;
        kept += wa::sampler_for(seas[hot]) == first ? 1u : 0u;
    }
    std::printf("the sea in use kept over %u of %u new seas, %llu samplers built\n", kept, others, static_cast<unsigned long long>(wa::sampler_builds() - before));
    JAGE_CHECK(kept == others && wa::sampler_builds() - before == others);
}

// The sea at a point: a stair's bits on it, no jump at its edge, and the growth law's Hs and Monahan's share of the continuous sea state
JAGE_TEST(sea_point, continuous_across_the_stairs_with_the_growth_law_at_the_point) {
    e::World w;
    wa::link_water_components();
    jage::weather::link_weather_components();
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    const e::Entity we = w.create<jage::weather::Weather>();
    jage::weather::Weather& weather = *w.get<jage::weather::Weather>(we);
    weather.preset = jage::weather::WeatherPreset::Clear;
    weather.target = jage::weather::WeatherPreset::Storm;
    weather.transition_seconds = 24;  // a stair a second at 60 Hz
    const wa::Vec3 at{12, 3, -40};
    std::uint32_t on_stair = 0, stair_bits = 0;
    double point_edge = 0, point_inside = 0, water_edge = 0;
    float last_point = 0, last_water = 0, last_stair = -1;
    for (std::uint64_t step = 0; step <= 26 * 60; ++step) {
        const wa::SeaPoint sp = wa::sea_point(w, step, 60, at);
        wa::SurfaceSample ss;
        JAGE_CHECK(sp.present && wa::sample_water(w, at, step, 60, ss));
        const jage::weather::Stairs st = jage::weather::resolve_stairs(weather, step, 60);
        if (st.fraction == 0) {
            ++on_stair;
            stair_bits += sp.surface == ss.height ? 1u : 0u;
        }
        const bool edge = step > 0 && st.lower.wind_speed != last_stair;
        if (step > 0) {
            const double dp = std::fabs(static_cast<double>(sp.surface - last_point)), dw = std::fabs(static_cast<double>(ss.height - last_water));
            if (edge) { point_edge = std::max(point_edge, dp); water_edge = std::max(water_edge, dw); }
            else point_inside = std::max(point_inside, dp);
        }
        last_point = sp.surface;
        last_water = ss.height;
        last_stair = st.lower.wind_speed;
    }
    std::printf("on a stair %u of %u the sampled bits; the largest step of the point's surface at a stair's edge %.4f m, between edges %.4f m; sample_water's at an edge %.4f m\n",
                stair_bits, on_stair, point_edge, point_inside, water_edge);
    JAGE_CHECK(on_stair > 0 && stair_bits == on_stair);
    JAGE_CHECK(point_edge <= point_inside && water_edge > 2 * point_inside);
    // the continuous sea state at the point: its growth law Hs and whitecap share; the closed forms at their winds
    const jage::weather::ResolvedWeather r = jage::weather::resolve(w, 12 * 60 + 30, 60, wa::Vec3{at.x, 0, at.z});
    const wa::SeaState here = wa::sea_state(*w.get<wa::Ocean>(oe), r);
    const wa::SeaPoint mid = wa::sea_point(w, 12 * 60 + 30, 60, at);
    JAGE_CHECK(mid.significant_wave_height == wa::growth_law_wave_height(here) && mid.whitecaps == wa::whitecap_share(here.wind_speed));
    wa::SeaState full = here;
    full.wind_speed = 24;
    full.fetch_km = 1e5f;  // past full development, the fetch capped at gF/U^2 = 22000: 0.0016 sqrt(22000) U^2 / g
    JAGE_CHECK(std::fabs(wa::growth_law_wave_height(full) - 0.0016f * std::sqrt(22000.0f) * 24 * 24 / 9.81f) < 1e-3f);
    JAGE_CHECK(std::fabs(wa::whitecap_share(9) - 0.006891f) < 2e-6f && std::fabs(wa::whitecap_share(13) - 0.024148f) < 5e-6f && wa::whitecap_share(0) == 0 && wa::whitecap_share(200) == 1);
}

// Acceptance: one weather state drives the sea: wind from a Weather changes the waves (Follow), Manual keeps the authored sea.
JAGE_TEST(weather, wind_changes_the_waves) {
    e::World w;
    wa::link_water_components();
    jage::weather::link_weather_components();
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    const e::Entity we = w.create<jage::weather::Weather>();
    w.get<jage::weather::Weather>(we)->preset = jage::weather::WeatherPreset::Clear;
    const float calm = wa::ocean_at(w, 1, 30).sampler->significant_wave_height();
    w.get<jage::weather::Weather>(we)->preset = jage::weather::WeatherPreset::Storm;
    const float storm = wa::ocean_at(w, 1, 30).sampler->significant_wave_height();
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    const float manual = wa::ocean_at(w, 1, 30).sampler->significant_wave_height();
    const float swell = wa::Sampler(wa::sea_state(wa::Ocean{})).significant_wave_height();
    std::printf("hs clear %.2f m storm %.2f m manual swell %.2f m\n", static_cast<double>(calm), static_cast<double>(storm), static_cast<double>(manual));
    JAGE_CHECK(storm > 3 * calm && manual == swell);
}

JAGE_TEST(sampler, only_editing_the_outline_invalidates_the_same_world_sample) {
    wa::link_water_components();
    e::World world;
    const auto lake = world.create<Transform, wa::Water, wa::LakeOutline>();
    world.get<wa::LakeOutline>(lake)->points = {{-4,-4},{4,-4},{4,4},{-4,4}};
    wa::SurfaceSample sample;
    const auto inside = [&] { return wa::sample_water(world, {3,0,0}, 1, 60, sample); };
    JAGE_CHECK(inside() && sample.surface == lake);
    world.get<wa::LakeOutline>(lake)->points[1].x = 0;
    JAGE_CHECK(!inside());
    world.get<wa::LakeOutline>(lake)->points[1].x = 4;
    JAGE_CHECK(inside() && sample.surface == lake);
}

JAGE_TEST(buoyancy, a_notch_and_an_island_stay_dry_for_samples_and_floats) {
    wa::link_water_components();
    p::link_physics_components();
    e::World world;
    const auto lake = world.create<Transform, wa::Water, wa::LakeOutline>();
    world.get<Transform>(lake)->position = {10, 4, 20};
    world.get<Transform>(lake)->scale = {2, 1, 3};
    auto& input = *world.get<wa::LakeOutline>(lake);
    input.points = {{0,0},{8,0},{8,3},{4,3},{4,8},{0,8}, {1,1},{2,1},{2,2},{1,2}};
    input.islands = {6};
    const auto shape = wa::lake_shape(input, {2, 3});
    JAGE_CHECK(shape.error.empty() && shape.covers(0, 0) && !shape.covers(1.5, 1.5));
    JAGE_CHECK(shape.shore_distance({3.75f, 4}, 2) == 0.5f && shape.shore_distance({2.25f, 1.5f}, 2) == 0.5f);
    for (const auto divisions : {0u, 8u}) {
        const auto mesh = shape.triangles(divisions);
        double area = 0;
        for (std::size_t i = 0; i + 2 < mesh.size(); i += 3) {
            const auto a = mesh[i], b = mesh[i+1], c = mesh[i+2];
            const float twice = (b.y-a.y)*(c.x-a.x) - (b.x-a.x)*(c.y-a.y);
            JAGE_CHECK(twice > 0 && shape.covers(double(a.x+b.x+c.x)/3, double(a.y+b.y+c.y)/3));
            area += double(twice) / 2;
        }
        JAGE_CHECK(area == 43);
    }
    const auto wet = [&](float x, float y, float z) {
        wa::SurfaceSample sample;
        return wa::sample_water(world, {x,y,z}, 1, 60, sample) && sample.surface == lake && sample.height == 5;
    };
    JAGE_CHECK(wet(24, 4, 23) && !wet(24, 4, 35) && !wet(13, 4, 24.5f));
    JAGE_CHECK(wet(24, 1, 23) && !wet(24, 0.99f, 23));
    const auto ball = [&](float x, float z) {
        const auto b = world.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
        world.get<Transform>(b)->position = {x, 4, z};
        world.get<wa::Buoyant>(b)->points.push_back(wa::BuoyancyPoint{{}, 0.2f});
        return b;
    };
    const auto arm = ball(24, 23), island = ball(13, 24.5f), notch = ball(24, 35);
    p::sync(world);
    wa::apply_buoyancy(world, 1, 60, 1.0/60, 1.0f/60);
    JAGE_CHECK(world.get_read<wa::Buoyant>(arm)->submerged > 0.99f);
    JAGE_CHECK(world.get_read<wa::Buoyant>(island)->submerged == 0 && world.get_read<wa::Buoyant>(notch)->submerged == 0);
    p::release(world);
    world.get<wa::LakeOutline>(lake)->points[1] = {5,0};
    JAGE_CHECK(!wet(24, 4, 23));
    world.remove(lake, e::type_id<wa::LakeOutline>());
    JAGE_CHECK(wet(13, 4, 24.5f) && !wet(24, 4, 23));
}

JAGE_TEST(sampler, lake_rings_are_simple_smooth_by_choice_and_indexed_by_height) {
    wa::LakeOutline input;
    input.points = {{0,0},{10,0},{10,10},{0,10}};
    const auto square = wa::lake_shape(input);
    JAGE_CHECK(square.edges.size() == 4 && !square.covers(5, -1) && square.triangles().size() == 6);
    input.smooth = {1};
    input.chord_error = 0.2f;
    const auto round = wa::lake_shape(input);
    input.chord_error = 0.01f;
    const auto finer = wa::lake_shape(input);
    JAGE_CHECK(round.covers(5, -1) && finer.edges.size() > round.edges.size());
    for (const auto edge : finer.edges) JAGE_CHECK(round.shore_distance(edge.a, 1) <= 0.201f);
    input.smooth.clear();
    input.points = {{0,0},{4,4},{0,5},{5,0}};
    JAGE_CHECK(!wa::lake_shape(input).error.empty());
    input.points = {{0,0},{8,0},{8,8},{0,8},{0,2},{2,2},{1,3}};
    input.islands = {4};
    JAGE_CHECK(!wa::lake_shape(input).error.empty());
    input.points[4] = {9,1};
    JAGE_CHECK(!wa::lake_shape(input).error.empty());
    input.points.clear();
    input.islands.clear();
    for (int i = 0; i < 2000; ++i) {
        const double a = double(i) * (6.283185307179586 / 2000);
        input.points.push_back({float(150 * std::cos(a)), float(125 * std::sin(a))});
    }
    const auto survey = wa::lake_shape(input);
    std::size_t total = 0, worst = 0;
    for (int i = 0; i < 200; ++i) {
        std::size_t count = 0;
        JAGE_CHECK(survey.covers(0, -124.375 + double(i) * 1.25, &count));
        total += count;
        worst = std::max(worst, count);
    }
    std::printf("    2000 edges, 200 probes, %zu candidates, worst %zu, %zu bands\n", total, worst, survey.bands.size());
    JAGE_CHECK(survey.edges.size() == 2000 && total < 2000 && worst < 80);
}

// Acceptance: a body floats where Archimedes puts it: a 1 m cube of 400 kg on a lake settles at 0.4 m draft (within 3 cm).
JAGE_TEST(buoyancy, a_box_floats_at_its_archimedes_draft) {
    e::World w;
    wa::link_water_components();
    p::link_physics_components();
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<wa::Water>(lake)->size = {50, 4, 50};
    w.get<Transform>(lake)->position = {0, -2, 0};
    const e::Entity box = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
    w.get<Transform>(box)->position = {0, 1, 0};
    w.get<p::RigidBody>(box)->mass = 400;
    w.get<p::RigidBody>(box)->allow_sleep = false;
    wa::Buoyant& b = *w.get<wa::Buoyant>(box);
    b.density = 1000;
    // eight unit-volume corners: spheres of 0.125 m3 each make the 1 m3 cube
    const float r = std::cbrt(0.125f * 3.0f / (4.0f * 3.14159265f));
    for (const float x : {-0.25f, 0.25f})
        for (const float z : {-0.25f, 0.25f})
            for (const float y : {-0.25f, 0.25f}) b.points.push_back(wa::BuoyancyPoint{{x, y, z}, r});
    for (std::uint64_t s = 1; s <= 600; ++s) {
        wa::apply_buoyancy(w, s, 60, static_cast<double>(s) / 60.0, 1.0f / 60);
        p::step(w, 1.0f / 60);
    }
    const float y = w.get_read<Transform>(box)->position.y;
    std::printf("cube centre at %.3f m, submerged %.3f\n", static_cast<double>(y), static_cast<double>(w.get_read<wa::Buoyant>(box)->submerged));
    JAGE_CHECK(std::fabs(w.get_read<wa::Buoyant>(box)->submerged - 0.4f) < 0.03f);
    const float start = w.get_read<Transform>(box)->position.x;
    JAGE_CHECK(wa::set_flow_field(w, lake, {{-25, -25}, {25, 25}, 1, 1, {{2, 0, 0}}}));
    for (std::uint64_t s = 601; s <= 720; ++s) {
        wa::apply_buoyancy(w, s, 60, static_cast<double>(s) / 60.0, 1.0f / 60);
        p::step(w, 1.0f / 60);
    }
    const float drift = w.get_read<Transform>(box)->position.x - start;
    std::printf("drift in a 2 m/s current over two seconds %.3f m\n", static_cast<double>(drift));
    JAGE_CHECK(drift > 0.3f && drift < 4.0f);
    p::release(w);
}

// Bug: the wave frame came from the first origin a session saw, a v1 document anchored at {6378137, 0, 0} and a missing frame fell back.
JAGE_TEST(buoyancy, a_saved_world_floats_the_same_on_a_server_a_late_joiner_a_restore_and_from_a_v1_document) {
    wa::link_water_components();
    p::link_physics_components();
    jage::geo::link_components();
    using jage::core::json::Array;
    using jage::core::json::Object;
    using jage::core::json::Value;
    const jage::core::Vec3d authored = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(54.5, 10.5, 90, 100000);
    const jage::core::Vec3d current = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
    constexpr std::uint64_t step = 1296000;
    const auto ecef_value = [](const jage::core::Vec3d& v) { return Value(Array{Value(v.x), Value(v.y), Value(v.z)}); };
    // each document saved and loaded again: version 2 with its frame, version 1 with its ecef alone, version 2 without a frame
    const auto saved = [&](const char* tag, Value origin_json, jage::scene::Document& out) {
        const jage::test::TempDir dir(std::string("water-frame-") + tag);
        jage::scene::Document doc;
        doc.set_name(tag);
        doc.create("Origin", {}).components["WorldOrigin"] = std::move(origin_json);
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.save(dir.path(), issues) && issues.empty());
        JAGE_CHECK(out.load(dir.path(), issues) && issues.empty());
    };
    jage::scene::Document v2, v1, frameless;
    saved("v2", Value(Object{{"$v", Value(std::int64_t{2})}, {"ecef", ecef_value(authored)}, {"frame_ecef", ecef_value(authored)}}), v2);
    saved("v1", Value(Object{{"ecef", ecef_value(authored)}}), v1);
    saved("none", Value(Object{{"$v", Value(std::int64_t{2})}, {"ecef", ecef_value(authored)}}), frameless);
    const auto origin_of = [](e::World& w) -> e::Entity {
        e::Query origins(w, e::QueryDesc{{e::type_id<jage::geo::WorldOrigin>()}, {}, {}, {}, true});
        for (e::ChunkView& v : origins.chunks())
            if (v.count > 0) return v.entities()[0];
        return e::kNullEntity;
    };
    // the server moves 100 km east; a late joiner writes the server's origin before its own start
    auto build = [&](e::World& w, const jage::scene::Document& doc, bool joined) {
        const jage::scene::Instantiated inst = jage::scene::instantiate(doc, w);
        JAGE_CHECK(inst.issues.empty());
        const e::Entity origin = origin_of(w);
        JAGE_CHECK(origin.valid());
        if (joined) w.get<jage::geo::WorldOrigin>(origin)->ecef = current;
        jage::sim::Simulation sim(w, 60);
        jage::geo::FloatingOrigin floating(sim);
        JAGE_CHECK(floating.valid());
        if (!joined) {
            floating.request(current);
            JAGE_CHECK(sim.run(1) == 1);
        }
        const e::Entity ocean = w.create<Transform, wa::Ocean>();
        w.get<wa::Ocean>(ocean)->weather = wa::WeatherLink::Manual;
        w.get<wa::Ocean>(ocean)->seed = 2026;
        const e::Entity hull = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
        w.get<p::RigidBody>(hull)->allow_sleep = false;
        w.get<wa::Buoyant>(hull)->points.push_back(wa::BuoyancyPoint{{0, 0, 0}, 0.5f});
        w.get<Transform>(ocean)->position = {};
        w.get<Transform>(hull)->position = {25, 0.1f, -120};
        const jage::scene::SceneOrigin* scene_origin = w.get_read<jage::scene::SceneOrigin>(origin);
        JAGE_CHECK(scene_origin != nullptr && scene_origin->frame_ecef.x == authored.x && scene_origin->frame_ecef.y == authored.y && scene_origin->frame_ecef.z == authored.z);
        return hull;
    };
    auto sample = [&](e::World& w, e::Entity hull) {
        p::sync(w);
        wa::apply_buoyancy(w, step, 60, step_seconds(step), 1.0f / 60.0f);
        return w.get_read<wa::Buoyant>(hull)->submerged;
    };

    e::World server, late, legacy;
    const e::Entity server_hull = build(server, v2, false), late_hull = build(late, v2, true), legacy_hull = build(legacy, v1, true);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(server, bytes, error));
    const float server_submerged = sample(server, server_hull);
    const float late_submerged = sample(late, late_hull);
    const float legacy_submerged = sample(legacy, legacy_hull);
    JAGE_CHECK(server_submerged > 0.0f && server_submerged < 1.0f);
    JAGE_CHECK(std::memcmp(&server_submerged, &late_submerged, sizeof(float)) == 0);
    JAGE_CHECK(std::memcmp(&server_submerged, &legacy_submerged, sizeof(float)) == 0);

    const std::shared_ptr<const e::Snapshot> snapshot = e::Snapshot::open(std::move(bytes), error);
    e::World restored;
    JAGE_CHECK(snapshot != nullptr && e::restore(restored, *snapshot, error));
    jage::sim::Simulation restored_sim(restored, 60);
    jage::geo::FloatingOrigin restored_origin(restored_sim);
    const float restored_submerged = sample(restored, server_hull);
    std::printf("buoyancy 100 km from the authored frame: server %.9g, late %.9g, restored %.9g, v1 %.9g\n", static_cast<double>(server_submerged), static_cast<double>(late_submerged),
                static_cast<double>(restored_submerged), static_cast<double>(legacy_submerged));
    JAGE_CHECK(std::memcmp(&server_submerged, &restored_submerged, sizeof(float)) == 0);

    // a document without a frame starts no floating origin, and a SceneOrigin without one has no sea
    e::World unframed;
    JAGE_CHECK(jage::scene::instantiate(frameless, unframed).issues.empty());
    {
        jage::sim::Simulation sim(unframed, 60);
        const jage::geo::FloatingOrigin floating(sim);
        JAGE_CHECK(!floating.valid() && floating.error().find("authored frame") != std::string::npos);
    }
    const e::Entity bare = origin_of(unframed);
    JAGE_CHECK(!unframed.has<jage::scene::SceneOrigin>(bare));
    (void)unframed.add(bare, e::type_id<jage::scene::SceneOrigin>());
    unframed.get<jage::scene::SceneOrigin>(bare)->ecef = {authored.x, authored.y, authored.z};
    const e::Entity sea = unframed.create<Transform, wa::Ocean>();
    unframed.get<wa::Ocean>(sea)->weather = wa::WeatherLink::Manual;
    JAGE_CHECK(wa::ocean_at(unframed, step, 60).refused);
    p::release(server);
    p::release(late);
    p::release(legacy);
    p::release(restored);
}

// Bug: the wave phase frame turned the sea's vertical by the angle between the anchor's and the origin's (0.9 degrees 100 km out).
JAGE_TEST(wave_frame, a_moved_origin_keeps_the_seas_vertical_and_heights_at_100_and_500_km) {
    wa::link_water_components();
    namespace cg = jage::core::geo;
    const jage::core::Vec3d authored = cg::to_ecef({54.5, 10.5, 0});
    constexpr std::uint64_t step = 1296000;
    const auto sea_at = [&](e::World& w, const jage::core::Vec3d& origin) {
        const e::Entity o = w.create<jage::scene::SceneOrigin>();
        w.get<jage::scene::SceneOrigin>(o)->ecef = {origin.x, origin.y, origin.z};
        w.get<jage::scene::SceneOrigin>(o)->frame_ecef = {authored.x, authored.y, authored.z};
        const e::Entity ocean = w.create<Transform, wa::Ocean>();
        w.get<wa::Ocean>(ocean)->preset = wa::OceanPreset::Calm;
        w.get<wa::Ocean>(ocean)->weather = wa::WeatherLink::Manual;
        w.get<wa::Ocean>(ocean)->seed = 2026;
        return wa::ocean_at(w, step, 60);
    };
    e::World home;
    const wa::OceanBinding still = sea_at(home, authored);
    const auto still_phases = wa::sea_phases(still, step_seconds(step));
    for (const double metres : {100000.0, 500000.0}) {
        const cg::GeodesicDirect east = cg::geodesic_direct(54.5, 10.5, 90, metres);
        const jage::core::Vec3d moved = cg::to_ecef({east.lat2, east.lon2, 0});
        e::World w;
        const wa::OceanBinding sea = sea_at(w, moved);
        const double* m = sea.phase_rotation.m;
        // the vertical maps onto itself bit for bit: a calm normal stays (0, 1, 0)
        JAGE_CHECK(!sea.refused && m[1] == 0 && m[3] == 0 && m[4] == 1 && m[5] == 0 && m[7] == 0 && sea.phase_offset.y == 0);
        const auto phases = wa::sea_phases(sea, step_seconds(step));
        const cg::LocalFrame from = cg::enu_frame_at(moved), to = cg::enu_frame_at(authored);
        double worst_tilt = 0, worst_height = 0;
        for (int i = -4; i <= 4; ++i)
            for (int k = -4; k <= 4; ++k) {
                const double x = 12.5 * i, z = 12.5 * k;
                const jage::core::Vec3d at_home = cg::transfer(from, to, {x, 0, z});
                const wa::OceanSample a = wa::sample_sea(sea, phases, x, z), b = wa::sample_sea(still, still_phases, at_home.x, at_home.z);
                worst_tilt = std::max(worst_tilt, std::fabs(static_cast<double>(a.normal.y) - static_cast<double>(b.normal.y)));
                worst_height = std::max(worst_height, std::fabs(static_cast<double>(a.height) - static_cast<double>(b.height)));
            }
        std::printf("%.0f km from the authored frame: normal y off by %.3e, height by %.3e m against the sea at home\n", metres / 1000, worst_tilt, worst_height);
        JAGE_CHECK(worst_tilt < 1e-5 && worst_height < 1e-3);
    }
}

// Acceptance (manual 37, "Wakes"): a WakeEmitter moved at 4 m/s for 30 s keeps its path with ages 0 to 30 s, drifted by a lake's
// 0.5 m/s flow times the age in a flowing lake, each sample the emitter's load; twelve emitters cost under 0.1 ms a step.
JAGE_TEST(wake_emitter, the_head_follows_the_last_step_and_the_tail_drifts_only_to_the_picture) {
    e::World w;
    wa::link_water_components();
    const auto lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -2, 0};
    w.get<wa::Water>(lake)->size = {600, 4, 600};
    w.get<wa::Water>(lake)->flow = {0, 0.5f};
    const auto boat = w.create<Transform, wa::WakeEmitter>();
    jage::sim::Simulation sim(w, 30);
    for (const float x : {0.0f, 1.0f, 1.25f}) {
        w.get<Transform>(boat)->position.x = x;
        (void)sim.run(1);
    }
    const auto drawn = wa::picture_wakes(w, 0.75 / 30);
    JAGE_CHECK(drawn.size() == 1 && drawn.front().samples.size() == 2);
    if (drawn.size() != 1 || drawn.front().samples.size() != 2) return;
    const auto& samples = drawn.front().samples;
    JAGE_CHECK(std::fabs(samples[0].x - 1.0625) < 1e-6 && samples[0].z == 0);
    JAGE_CHECK(std::fabs(samples[1].z - 0.5 * 1.25 / 30) < 1e-6);
    const auto kept = wa::wakes(w);
    JAGE_CHECK(kept.size() == 1 && !kept.front().samples.empty() && kept.front().samples.front().x == 1.25);
}

JAGE_TEST(wake_emitter, a_stop_and_turn_use_the_adjacent_hulls_between_trail_samples) {
    e::World w;
    wa::link_water_components();
    const auto lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -2, 0};
    w.get<wa::Water>(lake)->size = {600, 4, 600};
    const auto boat = w.create<Transform, wa::WakeEmitter>();
    jage::sim::Simulation sim(w, 30);
    for (int i = 0; i < 10; ++i) {
        w.get<Transform>(boat)->position.z = 0.4f * static_cast<float>(i);
        (void)sim.run(1);
    }
    w.get<Transform>(boat)->rotation = {0, 0.70710678f, 0, 0.70710678f};
    w.get<wa::WakeEmitter>(boat)->load = 0;
    (void)sim.run(1);
    for (const float share : {0.0f, 0.5f, 1.0f}) {
        const auto tracks = wa::picture_wakes(w, (1.0 - static_cast<double>(share)) / 30);
        JAGE_CHECK(tracks.size() == 1 && tracks.front().samples.size() == 2);
        if (tracks.size() != 1 || tracks.front().samples.empty()) return;
        const auto& head = tracks.front().samples.front();
        JAGE_CHECK(std::fabs(head.heading - 90 * share) < 1e-4f);
        JAGE_CHECK(std::fabs(head.speed - 12 * (1 - share)) < 1e-4f && head.propeller == 1 - share);
    }
}

JAGE_TEST(wake_emitter, repeating_a_step_keeps_only_the_hulls_that_emitted_this_time) {
    e::World w;
    wa::link_water_components();
    const auto kept = w.create<Transform, wa::WakeEmitter>();
    const auto gone = w.create<Transform, wa::WakeEmitter>();
    jage::sim::Simulation sim(w, 30);
    const auto start = sim.state();
    (void)sim.run(1);
    JAGE_CHECK(wa::wakes(w).size() == 2);
    w.destroy(gone);
    std::string error;
    JAGE_CHECK(sim.restore(start, error));
    w.get<Transform>(kept)->position.x = 1;
    (void)sim.run(1);
    const auto drawn = wa::picture_wakes(w, 0.5 / 30);
    JAGE_CHECK(drawn.size() == 1 && !drawn.front().samples.empty() && std::fabs(drawn.front().samples.front().x - 0.5) < 1e-6);
}

JAGE_TEST(wake_emitter, a_track_on_the_path_moved_with_the_flow) {
    for (const float flow : {0.0f, 0.5f}) {
        e::World w;
        wa::link_water_components();
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<wa::Water>(lake)->size = {600, 4, 600};
        w.get<wa::Water>(lake)->flow = {0, flow};
        w.get<Transform>(lake)->position = {0, -2, 0};
        e::Entity boat = w.create<Transform, wa::WakeEmitter>();
        // heading along +x: a quarter turn about y
        w.get<Transform>(boat)->rotation = {0, 0.70710678f, 0, 0.70710678f};
        w.get<Transform>(boat)->position = {-60, 0, 0};
        w.get<wa::WakeEmitter>(boat)->load = 0.25f;
        {
            jage::sim::Simulation sim(w, 60);
            jage::sim::System mover;
            mover.name = "test.wake_mover";
            mover.subsystem = "water";
            mover.group = jage::sim::Group::Simulation;
            mover.user = &boat;
            mover.main = [](e::World& world, const jage::sim::Tick& tick, void* user) {
                world.get<Transform>(*static_cast<e::Entity*>(user))->position = {static_cast<float>(-60.0 + 4.0 * tick.elapsed), 0, 0};
            };
            std::string error;
            JAGE_CHECK(sim.add(std::move(mover), &error) != jage::sim::kNoSystem);
            (void)sim.run(1800);
        }
        const std::vector<wa::WakeTrack> tracks = wa::wakes(w);
        JAGE_CHECK(tracks.size() == 1);
        if (tracks.size() != 1) continue;
        const wa::WakeTrack& t = tracks[0];
        double worst = 0, speed_off = 0, heading_off = 0, load_off = 0;
        for (std::size_t i = 1; i < t.samples.size(); ++i) {
            const wa::WakeSample& s = t.samples[i];
            const double at = t.time - static_cast<double>(s.age);
            worst = std::max({worst, std::fabs(s.x - (-60.0 + 4.0 * at)), std::fabs(s.z - static_cast<double>(flow) * static_cast<double>(s.age))});
            if (i + 1 < t.samples.size()) speed_off = std::max(speed_off, std::fabs(static_cast<double>(s.speed) - std::hypot(4.0, static_cast<double>(flow))));
            heading_off = std::max(heading_off, std::fabs(static_cast<double>(s.heading) - 90.0));
            load_off = std::max(load_off, std::fabs(static_cast<double>(s.propeller) - 0.25));
        }
        const float oldest = t.samples.back().age;
        std::printf("flow %.1f m/s: %zu samples, ages %.3f to %.3f s, the largest distance from the path moved with the flow %.2e m, speed off by %.2e m/s, heading by %.2e degrees, time %.3f s\n",
                    static_cast<double>(flow), t.samples.size(), static_cast<double>(t.samples.front().age), static_cast<double>(oldest), worst, speed_off, heading_off, t.time);
        JAGE_CHECK(t.samples.front().age == 0 && oldest >= 29.9f && oldest <= 30.0f && t.samples.size() == 61);
        JAGE_CHECK(worst < 2e-3 && speed_off < 1e-3 && heading_off < 1e-3 && load_off == 0);
        JAGE_CHECK(std::fabs(static_cast<double>(t.length) - 12) < 1e-6 && std::fabs(t.time - 30.0) < 1e-9);
    }
    // the cost: twelve emitters on a lake for 60 s at 60 Hz, the system's mean time a step after the first 10 s
    std::size_t tracks = 0;
    const auto measure = [&tracks]() {
        e::World w;
        wa::link_water_components();
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<wa::Water>(lake)->size = {2000, 4, 2000};
        w.get<wa::Water>(lake)->flow = {0.3f, 0.2f};
        w.get<Transform>(lake)->position = {0, -2, 0};
        std::vector<e::Entity> boats;
        for (int i = 0; i < 12; ++i) boats.push_back(w.create<Transform, wa::WakeEmitter>());
        std::uint64_t ns0 = 0, runs0 = 0, ns1 = 0, runs1 = 0;
        {
            jage::sim::Simulation sim(w, 60);
            jage::sim::System mover;
            mover.name = "test.wake_movers";
            mover.subsystem = "water";
            mover.group = jage::sim::Group::Simulation;
            mover.user = &boats;
            mover.main = [](e::World& world, const jage::sim::Tick& tick, void* user) {
                const auto& list = *static_cast<std::vector<e::Entity>*>(user);
                for (std::size_t i = 0; i < list.size(); ++i)
                    world.get<Transform>(list[i])->position = {static_cast<float>(-600.0 + 100.0 * static_cast<double>(i)), 0, static_cast<float>(5.0 * tick.elapsed - 150.0)};
            };
            std::string error;
            if (sim.add(std::move(mover), &error) == jage::sim::kNoSystem) return 1e9;
            (void)sim.run(600);
            wa::wake_emit_stats(ns0, runs0);
            (void)sim.run(3000);
            wa::wake_emit_stats(ns1, runs1);
        }
        tracks = wa::wakes(w).size();
        return runs1 > runs0 ? static_cast<double>(ns1 - ns0) / static_cast<double>(runs1 - runs0) / 1000.0 : 1e9;
    };
    jage::test::timing_bound("twelve WakeEmitters, the system a step", jage::test::Bound::Below, 100.0, "us", measure);
    JAGE_CHECK(tracks == 12);
}

JAGE_TEST(wake_emitter, a_track_stays_with_its_vessel_after_an_origin_move) {
    e::World w;
    wa::link_water_components();
    const e::Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<wa::Water>(lake)->size = {4000, 4, 4000};
    w.get<Transform>(lake)->position = {1000, -2, 0};
    const e::Entity boat = w.create<Transform, wa::WakeEmitter>();
    w.get<Transform>(boat)->position = {1000, 0, 0};
    jage::scene::OriginWatch move(w);
    (void)move.moved();

    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(sim.run(31));
    const std::vector<wa::WakeTrack> before = wa::wakes(w);
    JAGE_CHECK(before.size() == 1 && before[0].samples.size() >= 2);

    w.advance_tick();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(move.moved());
    for (const e::Entity entity : {lake, boat}) {
        Transform& t = *w.get<Transform>(entity);
        t.position = move.map(t.position);
        t.rotation = move.map_rotation(t.rotation);
    }
    const jage::core::Vec3d expected = move.map(jage::core::Vec3d{1000.0, 0.0, 0.0});
    JAGE_CHECK(sim.run(1));

    const std::vector<wa::WakeTrack> after = wa::wakes(w);
    JAGE_CHECK(after.size() == 1 && after[0].samples.size() >= 2);
    if (after.size() != 1) return;
    double worst = 0;
    for (const wa::WakeSample& sample : after[0].samples)
        worst = std::max({worst, std::fabs(sample.x - expected.x), std::fabs(sample.z - expected.z)});
    std::printf("origin-mapped wake with %zu samples, largest distance from the vessel %.2e m\n", after[0].samples.size(), worst);
    JAGE_CHECK(worst < 1e-6);
}

// Acceptance: the roll limit rights a hull heeled past it, a hull without one stays heeled further.
JAGE_TEST(roll_limit, a_righting_torque_beyond_the_limit) {
    float heel[2] = {0, 0};
    for (int limited = 0; limited < 2; ++limited) {
        e::World w;
        wa::link_water_components();
        p::link_physics_components();
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<wa::Water>(lake)->size = {50, 4, 50};
        w.get<Transform>(lake)->position = {0, -2, 0};
        const e::Entity hull = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
        w.get<Transform>(hull)->position = {0, 0.2f, 0};
        w.get<p::Collider>(hull)->size = {2, 0.8f, 5};
        w.get<p::RigidBody>(hull)->mass = 900;
        w.get<p::RigidBody>(hull)->center_of_mass = {0, 0.6f, 0};  // top-heavy: it wants to capsize
        w.get<p::RigidBody>(hull)->allow_sleep = false;
        wa::Buoyant& b = *w.get<wa::Buoyant>(hull);
        for (const float z : {-1.9f, 1.9f})
            for (const float x : {-0.4f, 0.4f}) b.points.push_back(wa::BuoyancyPoint{{x, -0.3f, z}, 0.5f});
        b.roll_limit = limited != 0 ? 15.0f : 0.0f;
        b.roll_stiffness = 4;
        w.get<p::RigidBody>(hull)->angular_velocity = {0, 0, 0.8f};
        for (std::uint64_t s = 1; s <= 300; ++s) {
            wa::apply_buoyancy(w, s, 60, static_cast<double>(s) / 60.0, 1.0f / 60);
            p::step(w, 1.0f / 60);
        }
        const jage::schema::Quat q = w.get_read<Transform>(hull)->rotation;
        heel[limited] = std::fabs(std::asin(std::clamp(2.0f * (q.w * q.z + q.x * q.y), -1.0f, 1.0f))) * 57.29578f;
        p::release(w);
    }
    std::printf("heel without limit %.1f deg, with a 15 deg limit %.1f deg\n", static_cast<double>(heel[0]), static_cast<double>(heel[1]));
    JAGE_CHECK(heel[1] < 22 && heel[1] < heel[0]);
}

// Acceptance (the river-map game's harbour): the boat on six Buoyant points rides the ocean around the graybox tower into the dock in calm
// (Clear), medium (Overcast) and rough (Rain) weather, its roll bounded per weather; one state hash with 1 and 4 workers, pinned per weather.
JAGE_TEST(open_sea, the_boat_rides_the_ocean_identically_on_every_worker_count) {
    constexpr std::uint64_t kPinned[3] = {0x41bb7b2926436503ull, 0x8098639329090efaull, 0x1cdd80ccdeca5dbeull};
    // the roll bounds per weather in degrees, in the waypoint turns and on a held course (measured 12.0 and 9.0, 18.6 and 16.9, 28.4 and 18.8)
    constexpr float kTurnRoll[3] = {13, 20, 30}, kWaveRoll[3] = {10, 17, 20};
    for (std::uint32_t weather = 0; weather < 3; ++weather) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(1);
        const wa::OpenSeaReport single = wa::run_open_sea(1200, weather);
        jage::jobs::stop();
        jage::jobs::start(4);
        const wa::OpenSeaReport a = wa::run_open_sea(1200, weather);
        std::printf("open sea %u: hash %016llx boat %.2f %.2f %.2f roll %.1f (turning %.1f, holding course %.1f) pitch %.1f freeboard %.2f dock %d afloat %d hs %.2f step %.0f us buoyancy %.0f us\n", weather,
                    static_cast<unsigned long long>(a.hash), static_cast<double>(a.boat.x), static_cast<double>(a.boat.y), static_cast<double>(a.boat.z), static_cast<double>(a.max_roll),
                    static_cast<double>(a.turn_roll), static_cast<double>(a.wave_roll), static_cast<double>(a.max_pitch), static_cast<double>(a.mean_freeboard), static_cast<int>(a.boat_hit_dock), static_cast<int>(a.afloat),
                    static_cast<double>(a.significant_wave_height), a.step_us, a.buoyancy_us);
        JAGE_CHECK(a.hash == single.hash);
        JAGE_CHECK(a.hash == kPinned[weather]);
        JAGE_CHECK(a.afloat && a.boat_hit_dock);
        JAGE_CHECK(a.turn_roll <= kTurnRoll[weather] && a.wave_roll <= kWaveRoll[weather] && a.max_roll == std::max(a.turn_roll, a.wave_roll));
    }
}

namespace {
double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v.size() % 2 == 1 ? v[v.size() / 2] : 0.5 * (v[v.size() / 2 - 1] + v[v.size() / 2]);
}
void print_debris(const char* what, const wa::DebrisReport& d) {
    std::printf("%s on %u workers: hash %016llx, %u of %u afloat, buoyancy %.1f us a step (median block %.1f): time terms %.1f, points %.1f, forces %.1f; "
                "%llu points sampled and %llu short-pathed over the run\n", what, d.workers, static_cast<unsigned long long>(d.hash), d.afloat, d.bodies, d.buoyancy_us, d.median_us,
                d.time_terms_us, d.points_us, d.forces_us, static_cast<unsigned long long>(d.sampled), static_cast<unsigned long long>(d.dry));
}
}  // namespace

JAGE_TEST(debris, batched_sampling_matches_individual_points) {
    // Partial groups on both sides of a zone border, including a non-finite point.
    {
        e::World w;
        boat_sea(w);
        for (const bool zone : {false, true}) {
            if (zone) edge_zone(w);
            const wa::OceanBinding o = wa::ocean_at(w, 600, 60);
            const auto phases = wa::sea_phases(o, 10.0);
            std::vector<double> xs, zs;
            for (int i = 0; i < 39; ++i) { xs.push_back(20.0 + 13.7 * i); zs.push_back(-120.0 + 3.1 * (i % 5)); }
            xs[11] = std::numeric_limits<double>::quiet_NaN();
            for (const std::size_t n : {std::size_t{37}, std::size_t{38}, std::size_t{39}}) {
                std::vector<wa::OceanSample> many(n);
                wa::sample_sea_many(o, phases, std::span<const double>(xs).first(n), std::span<const double>(zs).first(n), many);
                std::uint32_t same = 0;
                for (std::size_t i = 0; i < n; ++i) {
                    const wa::OceanSample one = wa::sample_sea(o, phases, xs[i], zs[i]);
                    if (std::memcmp(&one, &many[i], sizeof one) == 0) ++same;
                }
                std::printf("%s: %u of %zu points sampled at once are sample_sea's bits (seas %zu)\n", zone ? "across the edge zone" : "the world's sea", same, n, o.seas.size());
                JAGE_CHECK(same == n && o.seas.size() == (zone ? 2u : 1u));
            }
        }
    }
    // Interleave both paths on the same thread for the 200 crate points, in the authored frame and after an origin move.
    for (const bool moved : {false, true}) {
        e::World w;
        boat_sea(w);
        if (moved) {
            const jage::core::Vec3d authored{6378137.0, 0, 0};
            const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(0, 0, 90, 100000);
            const jage::core::Vec3d current = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
            const e::Entity origin = w.create<jage::scene::SceneOrigin>();
            w.get<jage::scene::SceneOrigin>(origin)->ecef = {current.x, current.y, current.z};
            w.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {authored.x, authored.y, authored.z};
        }
        const wa::OceanBinding o = wa::ocean_at(w, 600, 60);
        const auto phases = wa::sea_phases(o, 10.0);
        std::vector<double> xs, zs;
        for (int c = 0; c < 50; ++c)
            for (int k = 0; k < 4; ++k) {
                xs.push_back(1000.0 * (c + 0.5) / 50.0 + ((k & 1) != 0 ? 0.3 : -0.3));
                zs.push_back(-120.0 + 6.0 * ((c * 7) % 5 - 2) + ((k & 2) != 0 ? 0.3 : -0.3));
            }
        std::vector<wa::OceanSample> many(xs.size()), one(xs.size());
        const auto batched_share = [&] {
            std::vector<double> loop_us, batch_us, loop_wall_us, batch_wall_us;
            const int repetitions = jage::test::timing_asserted() ? 15 : 1;
            for (int rep = 0; rep < repetitions; ++rep) {
                const auto w0 = jage::platform::monotonic_ns(), t0 = jage::platform::thread_cpu_ns();
                for (std::size_t i = 0; i < xs.size(); ++i) one[i] = wa::sample_sea(o, phases, xs[i], zs[i]);
                const auto w1 = jage::platform::monotonic_ns(), t1 = jage::platform::thread_cpu_ns();
                wa::sample_sea_many(o, phases, xs, zs, many);
                const auto w2 = jage::platform::monotonic_ns(), t2 = jage::platform::thread_cpu_ns();
                loop_us.push_back(static_cast<double>(t1 - t0) / 1000.0);
                batch_us.push_back(static_cast<double>(t2 - t1) / 1000.0);
                loop_wall_us.push_back(static_cast<double>(w1 - w0) / 1000.0);
                batch_wall_us.push_back(static_cast<double>(w2 - w1) / 1000.0);
                JAGE_CHECK(std::memcmp(one.data(), many.data(), one.size() * sizeof one[0]) == 0);
            }
            const double batch = median_of(batch_us), loop = median_of(loop_us);
            const double ratio = batch / loop;
            std::printf("200 points %s on one thread (medians of %d): batch %.1f us CPU, %.1f us wall, loop %.1f us CPU, %.1f us wall, CPU ratio %.3f\n",
                        moved ? "after a 100 km origin move" : "in the authored frame", repetitions, batch, median_of(batch_wall_us), loop, median_of(loop_wall_us), ratio);
            return ratio;
        };
        // the share is asserted on the processors it was measured on, each with its own bound
        const std::string cpu = jage::platform::processor_name();
        const double share_bound = (cpu == "Apple M5 Max" || cpu == "Apple M5 Pro" || cpu == "Apple M1 Max") ? 0.75 : (cpu == "AMD Ryzen 5 7430U with Radeon Graphics" ? 1.15 : 0.0);
        if (share_bound > 0)
            jage::test::timing_bound(moved ? "water.debris moved-frame batched sampling" : "water.debris batched sampling", jage::test::Bound::AtMost, share_bound, "of the loop's CPU time", batched_share);
        else
            std::printf("%s batched sampling %.3f of the loop's CPU time: no bound on %s\n", moved ? "moved-frame" : "authored-frame", batched_share(), cpu.c_str());
    }
}

JAGE_TEST(debris, fifty_crates_split_the_work_and_keep_the_same_bits) {
    if (jage::jobs::started()) jage::jobs::stop();
    const auto run = [](unsigned workers, wa::DebrisPlace place, unsigned expected_jobs) {
        const jage::jobs::ScopedStart pool(workers);
        // Capture just the body creation step and one active step so no profiler ring wraps.
        jage::core::reset();
        const wa::DebrisReport step = wa::run_debris(50, 4, 2, 60, place);
        unsigned jobs = 0;
        for (const auto profile_snapshot = jage::core::capture(); const auto& zone : profile_snapshot.zones) {
            if (zone.name != "water.buoyancy.points") continue;
            JAGE_CHECK(zone.id != 0 && zone.worker < workers);
            ++jobs;
        }
        const char* label = place == wa::DebrisPlace::Dock ? "debris on the dock" : "debris";
        std::printf("%s on %u workers: %u point jobs in one active step, expected %u\n", label, step.workers, jobs, expected_jobs);
        JAGE_CHECK(step.workers == workers && step.steps == 2);
        JAGE_CHECK(step.sampled + step.dry == 200 && jobs == expected_jobs);
        const wa::DebrisReport d = wa::run_debris(50, 4, 600, 60, place);
        print_debris(label, d);
        JAGE_CHECK(d.workers == workers && d.steps == 600);
        return d;
    };
    // One worker samples inline. Four workers take twelve batches of 16 points and one of eight.
    for (const unsigned workers : {1u, 4u}) {
        const auto sea = run(workers, wa::DebrisPlace::Sea, workers == 1 ? 0u : 13u);
        JAGE_CHECK(sea.sampled == 200u * 599u && sea.dry == 0);
        JAGE_CHECK(sea.hash == 0xf538c83d0077577bull && sea.afloat == 50);
    }
    const auto dock = run(4, wa::DebrisPlace::Dock, 0);
    JAGE_CHECK(dock.sampled == 0 && dock.dry == 200u * 599u && dock.crest < 4.7f);
}

// Acceptance (manual 37, "Buoyancy cost"): crates dropped from over the crest bound and afloat on a lake 5 m over the sea skip the
// ocean's sampler and end in the state of sampling every point; the highest of 65536 samples is under the bound.
JAGE_TEST(short_path, crates_over_the_crest_bound_skip_the_sampler_with_the_same_state) {
    for (const wa::DebrisPlace place : {wa::DebrisPlace::Drop, wa::DebrisPlace::Lake}) {
        const bool lake = place == wa::DebrisPlace::Lake;
        std::uint64_t hash[2] = {0, 0};
        for (const bool on : {true, false}) {
            wa::buoyancy_short_path(on);
            const wa::DebrisReport d = wa::run_debris(50, 4, 120, 60, place);
            print_debris(lake ? (on ? "on the lake, the short path" : "on the lake, every point sampled") : (on ? "dropped, the short path" : "dropped, every point sampled"), d);
            hash[on ? 0 : 1] = d.hash;
            JAGE_CHECK(d.afloat == 50 && (on ? d.dry > 0 : d.dry == 0));
            if (lake && on) JAGE_CHECK(d.dry == 200u * 119u && d.sampled == 0);
        }
        wa::buoyancy_short_path(true);
        JAGE_CHECK(hash[0] == hash[1]);
    }
    // the highest of 65536 samples over 32 moments against the bound
    e::World w;
    boat_sea(w);
    const wa::OceanBinding o = wa::ocean_at(w, 600, 60);
    float top = -1e9f;
    std::vector<double> xs(2048), zs(2048);
    std::vector<wa::OceanSample> got(2048);
    for (int t = 0; t < 32; ++t) {
        for (std::size_t i = 0; i < xs.size(); ++i) { xs[i] = -800.0 + 0.39 * static_cast<double>(i) * (t + 1); zs[i] = 31.7 * static_cast<double>(i % 64) - 1000.0 + 3.3 * t; }
        wa::sample_sea_many(o, wa::sea_phases(o, 7.3 * t), xs, zs, got);
        for (const wa::OceanSample& g : got) top = std::max(top, g.height);
    }
    const float hs = o.sampler->significant_wave_height(), bound = wa::crest_bound(o);
    std::printf("crest bound %.3f m (Hs %.3f m), the highest of 65536 samples %.3f m, the amplitudes' sum %.3f m\n", static_cast<double>(bound), static_cast<double>(hs),
                static_cast<double>(top), o.sampler->amplitude_sum());
    JAGE_CHECK(bound == 3 * hs && top < bound && static_cast<double>(bound) < o.sampler->amplitude_sum());
    // with a 14 m/s zone the bound is its sea's
    edge_zone(w);
    const wa::OceanBinding z = wa::ocean_at(w, 600, 60);
    std::printf("with the 14 m/s zone: crest bound %.3f m\n", static_cast<double>(wa::crest_bound(z)));
    JAGE_CHECK(z.samplers.size() == 2 && wa::crest_bound(z) == 3 * z.samplers[1]->significant_wave_height() && wa::crest_bound(z) > bound);
}

namespace {
// the deck scene's pins: the roll bound is the soft limit's overshoot measured in the open sea's rough turns, the hashes these runs gave
constexpr float kDeckRollBound = 28.4f;
constexpr std::uint64_t kDeckHash = 0x05ab6b93964be87aull, kDeckShortHash = 0x26d3dddaab260022ull, kDeckDriveHash = 0x60eb45fd57686cbeull;
// the deck scene on each worker count in turn: the reports
std::vector<wa::DeckReport> deck_runs(std::uint32_t steps, bool drive, std::initializer_list<unsigned> worker_counts = {1u, 4u}) {
    std::vector<wa::DeckReport> out;
    for (const unsigned workers : worker_counts) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(workers);
        out.push_back(wa::run_deck(steps, drive));
        const wa::DeckReport& d = out.back();
        std::printf("deck%s on %u workers: hash %016llx, afloat %d, finite %d, on deck %d, roll %.2f deg, height above the deck %.4f m at rest, %.4f to %.4f, "
                    "penetration %.4f m, speed %.2f m/s, turned %.1f deg, Hs %.2f m, Tp %.2f s\n", drive ? " driven" : "", d.workers, static_cast<unsigned long long>(d.hash),
                    d.afloat, d.finite, d.on_deck, static_cast<double>(d.max_roll), static_cast<double>(d.rest_height), static_cast<double>(d.height_low),
                    static_cast<double>(d.height_high), static_cast<double>(d.max_penetration), static_cast<double>(d.speed), static_cast<double>(d.heading_change),
                    static_cast<double>(d.significant_wave_height), static_cast<double>(d.peak_period));
    }
    jage::jobs::stop();
    return out;
}
// the character's bounds on the deck: carried, at most 2 cm into it, its height within 5 cm of its rest height
bool deck_holds(const wa::DeckReport& d) {
    return d.afloat && d.finite && d.on_deck && d.max_penetration <= 0.02f && d.height_high - d.rest_height <= 0.05f && d.rest_height - d.height_low <= 0.05f;
}
}  // namespace

// Acceptance (manual 37, "The slice's highest sea"): the open-sea boat idles ten minutes at the highest sea, a character on its deck: afloat, roll
// within the soft limit's overshoot, no NaN, carried; one hash on four workers (the first minute under a sanitizer, its own hash).
JAGE_TEST(deck, a_character_stays_on_the_idle_boat_at_the_highest_sea) {
    const std::uint32_t steps = jage::test::sanitized() ? 3600 : 36000;
    const std::vector<wa::DeckReport> r = deck_runs(steps, false, {4u});
    for (const wa::DeckReport& d : r) {
        JAGE_CHECK(d.steps == steps && deck_holds(d) && d.max_roll <= kDeckRollBound);
        JAGE_CHECK(std::fabs(d.significant_wave_height - 4.92f) < 0.01f && std::fabs(d.peak_period - 11.42f) < 0.01f);
    }
    JAGE_CHECK(r[0].hash == (steps == 36000 ? kDeckHash : kDeckShortHash));
}

// Acceptance (manual 37, "The slice's highest sea"): the same boat driven at 3 m/s through a 90 degree turn at that sea carries the
// character on its deck; one hash with 1 and 4 workers.
JAGE_TEST(deck_drive, a_character_stays_on_the_boat_driven_through_a_turn_at_the_highest_sea) {
    const std::vector<wa::DeckReport> r = deck_runs(3600, true);
    for (const wa::DeckReport& d : r) JAGE_CHECK(d.steps == 3600 && deck_holds(d) && std::fabs(d.speed - 3.0f) < 0.2f && std::fabs(d.heading_change - 90.0f) < 5.0f);
    JAGE_CHECK(r[0].hash == r[1].hash && r[0].hash == kDeckDriveHash);
}

// The gust fronts' lee and ridges come from the physics' static ground, follow it when it changes, and stay away without one (manual 38)
JAGE_TEST(weather, the_static_ground_shelters_and_opens_the_gusts) {
    namespace ph = jage::physics;
    namespace wt = jage::weather;
    ph::link_physics_components();
    wt::link_weather_components();
    e::World world;
    wt::Weather& air = *world.get<wt::Weather>(world.create<wt::Weather>());
    air.preset = wt::WeatherPreset::Custom;
    air.wind_speed = 12; air.wind_direction = 90; air.gustiness = 0.5f;
    const auto exposure = [&](float x) { return wt::wind_sample(world, 600, 60, {x, 0, 0}).exposure; };
    const float bare = exposure(60);
    // a ridge 24 m high across the wind at x = 0 on ground 320 m wide
    const auto build = [&](e::Entity field, float height) {
        ph::ShapeData d;
        d.samples = 160;
        d.spacing = 2;
        for (int z = 0; z < 160; ++z)
            for (int x = 0; x < 160; ++x) d.heights.push_back(height * std::max(0.0f, 1.0f - std::fabs(static_cast<float>(x) * 2.0f - 159.0f) / 50.0f));
        ph::set_shape_data(world, field, d);
        ph::sync(world);
    };
    const e::Entity field = world.create<Transform, ph::Collider>();
    world.get<ph::Collider>(field)->shape = ph::ShapeKind::Heightfield;
    build(field, 24);
    const float windward = exposure(-120), ridge = exposure(0), lee = exposure(45);
    build(field, 0);
    const float levelled = exposure(45);
    std::printf("exposure without ground %.3f; windward %.3f, ridge %.3f, lee %.3f; the ridge taken away %.3f\n", static_cast<double>(bare), static_cast<double>(windward), static_cast<double>(ridge), static_cast<double>(lee), static_cast<double>(levelled));
    JAGE_CHECK(bare == 1 && std::fabs(windward - 1) < 0.05f && ridge > 1.15f && lee < 0.7f && std::fabs(levelled - 1) < 1e-3f);
    air.gust_shelter = 0;
    build(field, 24);
    JAGE_CHECK(exposure(45) == 1);
    ph::release(world);
}

// Acceptance: crates float down the canal city's canal and a ball in its pool in the rain; a boat beaches on the coast's heightfield
// as the weather turns to rain, its crates afloat. One state hash each with 1 and 4 workers, pinned for Linux and Windows CI.
JAGE_TEST(scenes, the_canal_city_and_the_coast_pass_identically_on_every_worker_count) {
    constexpr wa::AcceptanceScene kScenes[2] = {wa::AcceptanceScene::CanalCity, wa::AcceptanceScene::Coast};
    constexpr std::uint64_t kPinned[2] = {0xacf108dcd2744aeaull, 0xb10d353339f0be24ull};
    for (int i = 0; i < 2; ++i) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(1);
        const wa::SceneReport single = wa::run_scene(kScenes[i], 1800);
        jage::jobs::stop();
        jage::jobs::start(4);
        const wa::SceneReport a = wa::run_scene(kScenes[i], 1800);
        std::printf("scene %d: hash %016llx afloat %u of %u travelled %.1f m reached %d ground %.2f m rain %.2f hs %.2f m step %.0f us buoyancy %.0f us\n", i, static_cast<unsigned long long>(a.hash), a.afloat,
                    a.buoyant, static_cast<double>(a.travelled), static_cast<int>(a.reached), static_cast<double>(a.ground), static_cast<double>(a.rain), static_cast<double>(a.significant_wave_height), a.step_us, a.buoyancy_us);
        JAGE_CHECK(a.hash == single.hash);
        JAGE_CHECK(a.hash == kPinned[i]);
        JAGE_CHECK(a.afloat == a.buoyant && a.reached && a.rain > 0);
        JAGE_CHECK(a.travelled > (i == 0 ? 40.0f : 100.0f));
    }
}

// The scene command takes the coast by its word and refuses an unknown one; the coast fixture is coast.png.
JAGE_TEST(scenes, the_scene_command_takes_the_coast_and_refuses_an_unknown_word) {
    const jage::core::Command* ocean = jage::core::find_command("ocean");
    JAGE_CHECK(ocean != nullptr);
    if (ocean == nullptr) return;
    JAGE_CHECK(jage::core::run_command(*ocean, std::vector<std::string_view>{"scene", "--scene", "coast", "--steps", "2"}) == 0);
    JAGE_CHECK(jage::core::run_command(*ocean, std::vector<std::string_view>{"scene", "--scene", "shore", "--steps", "2"}) == 2);
    JAGE_CHECK(jage::platform::file_name(wa::coast_path()) == "coast.png" && jage::platform::exists(wa::coast_path()));
}

// Acceptance: a river is a spline sweep: inside its ribbon the surface is the ribbon's height and the water flows along the curve
// at flow_speed (turning with a bend), outside the profile's width there is no water.
JAGE_TEST(river_current, a_sudden_drop_has_a_level_lip_and_a_level_pool_after_reload) {
    wa::link_water_components();
    e::World world;
    namespace sp = jage::spline;
    sp::link_spline_components();
    const auto body = world.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    world.get<wa::Water>(body)->kind = wa::WaterKind::River;
    world.get<wa::Water>(body)->flow_speed = 2;
    auto& line = *world.get<sp::Spline>(body);
    line.points.clear();
    line.tension = 0;
    for (const float z : {-25.0f, 25.0f}) {
        line.points.push_back({0, z < 0 ? 4.0f : 0.0f, z});
        world.get<sp::SplineSweep>(body)->widths.push_back(8);
    }
    const wa::RiverSection path[] = {
        {{4, 4, -25}, {-4, 4, -25}}, {{4, 4, 0}, {-4, 4, 0}},
        {{4, 0, 0}, {-4, 0, 0}, wa::RiverStep{{0, 4, 0}, {0, 0, 0}, 8, 4}}, {{4, 0, 25}, {-4, 0, 25}}};
    wa::RiverCurrent river;
    wa::RiverInput input;
    input.infer_drops = false;
    input.fit_sheet = true;
    input.depth = 2;
    input.speed = 2;
    input.cell = 0.25f;
    std::string error;
    if (!wa::river_current(path, input, river, error)) { JAGE_CHECK(false); return; }
    river.field.drops = river.drops;
    std::vector<std::uint8_t> bytes;
    wa::FlowField loaded;
    if (!wa::encode_flow_field(river.field, bytes, error) || !wa::decode_flow_field(bytes, loaded, error) ||
        !wa::set_flow_field(world, body, loaded)) { JAGE_CHECK(false); return; }
    const auto check = [&](float x, float z, float level) {
        wa::SurfaceSample sample;
        return wa::sample_water(world, {x, level, z}, 0, 30, sample) && sample.surface == body && std::fabs(level - sample.height) < 0.001f;
    };
    JAGE_CHECK(check(0, -0.01f, 4) && check(0, 0.01f, 0));
    JAGE_CHECK(check(3.99f, -0.25f, 4) && check(3.99f, 0.25f, 0));
    JAGE_CHECK(!check(4.05f, 1, 0));
    JAGE_CHECK(loaded.drops.size() == 1 && loaded.drops.front().height == 4);
    wa::SurfaceSample outside;
    JAGE_CHECK(!wa::sample_water(world, {0, 0, 25.05f}, 0, 30, outside));
}

JAGE_TEST(river_current, a_buried_bank_narrows_and_a_step_feed_the_pool) {
    std::vector<wa::RiverSection> path;
    for (int i = 0; i <= 80; ++i) {
        const float z = static_cast<float>(i);
        const float y = i <= 36 ? 5.0f : i <= 46 ? 5 - (z - 36) * 0.3f : i <= 49 ? 2.0f : 0.0f;
        const float side = i >= 16 && i <= 23 ? 2.0f : 5.0f;
        path.push_back({{-side, y, z}, {side, y, z}});
    }
    wa::RiverInput input;
    input.cell = 0.25f;
    input.speed = 2;
    input.depth = 2;
    input.wet_depth = [](wa::Vec3 p, float) {
        if (p.z > 3 && p.z < 10 && p.x < -2.5f) return -1.0f;
        if (p.z > 26 && p.z < 29 && std::fabs(p.x) < 1) return 0.0f;
        return p.z > 51 && p.z < 65 ? 8.0f : 2.0f;
    };
    wa::RiverCurrent river, again;
    std::string error;
    const auto start = jage::platform::thread_cpu_ns();
    if (!wa::river_current(path, input, river, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    const auto ns = jage::platform::thread_cpu_ns() - start;
    const wa::FlowField& field = river.field;
    std::printf("    river %u x %u, %zu bytes, %.3f ms CPU, %.1f m2 wet\n", field.width, field.height,
                field.cells.size() * sizeof(wa::FlowCell) + field.white_water.size(), static_cast<double>(ns) / 1e6, river.wet_area);
    JAGE_CHECK(wa::river_current(path, input, again, error));
    JAGE_CHECK(again.field.cells.size() == field.cells.size() && std::memcmp(again.field.cells.data(), field.cells.data(), field.cells.size() * sizeof(wa::FlowCell)) == 0);
    JAGE_CHECK(again.field.white_water == field.white_water);
    const auto index = [&](float x, float z) {
        return static_cast<std::size_t>((z - field.min.y) / input.cell) * field.width + static_cast<std::size_t>((x - field.min.x) / input.cell);
    };
    const auto sample = [&](float x, float z) { return field.cells[index(x, z)]; };
    const float run = sample(0, 12).vz;
    std::printf("    run %.2f bank %.2f narrows %.2f slope %.2f pool %.2f wake %.2f foam %u\n", static_cast<double>(run),
                static_cast<double>(sample(4.75f, 12).vz), static_cast<double>(sample(0, 20).vz),
                static_cast<double>(sample(0, 41).vz), static_cast<double>(sample(0, 58).vz),
                static_cast<double>(sample(0, 30).turbulence), static_cast<unsigned>(field.white_water[index(0, 50)]));
    JAGE_CHECK(run > 1 && sample(4.75f, 12).vz < 0.25f * run);
    JAGE_CHECK(sample(-4, 6).vz == 0 && sample(0, 6).vz > run);
    JAGE_CHECK(sample(0, 20).vz > 1.4f * run && sample(0, 41).vz > 1.25f * run);
    JAGE_CHECK(sample(0, 27).vz == 0 && sample(0, 30).turbulence > 0.6f && sample(0, 30).vz < run);
    JAGE_CHECK(sample(0, 58).vz < 0.6f * run && sample(0, 58).turbulence < 0.1f);
    JAGE_CHECK(river.drops.size() == 1 && river.drops[0].height == 2 && river.drops[0].foot.z == 50);
    JAGE_CHECK(field.white_water[index(0, 50)] > 200 && field.white_water[index(0, 58)] == 0 && field.white_water[index(0, 35)] == 0);
    input.infer_drops = false;
    JAGE_CHECK(wa::river_current(path, input, again, error) && again.drops.empty() && again.field.white_water.empty());
    path[50].toe = wa::RiverStep{{0, 2, 49}, {0, 0, 50}, 8, 2};
    JAGE_CHECK(wa::river_current(path, input, again, error) && again.drops.size() == 1 && again.drops[0].width == 8);
    JAGE_CHECK(again.field.white_water[index(0, 50)] > 200 && again.drops[0].discharge > 0);
    input.wet_depth = [](wa::Vec3, float) { return 0.0f; };
    JAGE_CHECK(!wa::river_current(path, input, again, error) && !error.empty());
}


JAGE_TEST(river_current, a_mouth_owns_the_channel_up_to_the_receiver) {
    e::World world;
    wa::link_water_components();
    const auto body = world.create<Transform, wa::Water>();
    world.get<wa::Water>(body)->kind = wa::WaterKind::River;
    wa::RiverInput input;
    input.cell = 0.125f;
    input.infer_drops = false;
    input.speed = 2;
    input.depth = 2;
    std::string error;
    for (auto outlet : {wa::RiverOutlet::River, wa::RiverOutlet::Lake, wa::RiverOutlet::Sea}) {
        const float skew = outlet == wa::RiverOutlet::Sea ? 0.0f : 2.0f;
        const wa::Vec3 left{-3, 0, 20 - skew}, right{3, 0, 20 + skew};
        std::vector<wa::RiverSection> sections{{{-3, 3, 0}, {3, 3, 0}}, {{-3, 3, 15}, {3, 3, 15}},
            {{-3, 3, 20}, {3, 3, 20}}, {{-3, 0, 20}, {3, 0, 20}, wa::RiverStep{{0, 3, 20}, {0, 0, 20}, 6, 3}}};
        if (!wa::fit_mouth(sections, left, right, error)) { JAGE_CHECK(false); return; }
        input.outlet = outlet;
        input.drift = outlet == wa::RiverOutlet::Lake ? wa::Vec2{0.5f, 0} : wa::Vec2{};
        wa::RiverCurrent river;
        if (!wa::river_current(sections, input, river, error)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(river.drops.size() == 1 && river.drops[0].foot.y == 0 && river.drops[0].foot.z == 20);
        river.field.drops = std::move(river.drops);
        std::vector<std::uint8_t> bytes;
        wa::FlowField loaded;
        if (!wa::encode_flow_field(river.field, bytes, error) || !wa::decode_flow_field(bytes, loaded, error)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(loaded.outlet == outlet && loaded.sheet.size() > 2);
        const auto& toe = loaded.sheet.back();
        const auto& lip = loaded.sheet[loaded.sheet.size() - 2];
        JAGE_CHECK(toe.left.z == left.z && toe.right.z == right.z && toe.fall == 3 && toe.left.y == 0);
        JAGE_CHECK(lip.left.z == left.z && lip.right.z == right.z && lip.left.y == 3);
        if (!wa::set_flow_field(world, body, std::move(loaded))) { JAGE_CHECK(false); return; }
        wa::SurfaceSample sample;
        const auto wet = [&](float x, float z) { return wa::sample_water(world, {x, 3, z}, 0, 30, sample); };
        JAGE_CHECK(wet(0, 10) && sample.velocity.z > 1);
        for (const float x : {-1.5f, 0.0f, 1.5f}) {
            const float edge = 20 + skew * x / 3;
            JAGE_CHECK(wet(x, edge - 0.05f) && sample.height == 3);
            if (outlet != wa::RiverOutlet::River) JAGE_CHECK(std::fabs(sample.velocity.z) < 0.05f && std::fabs(sample.velocity.x - input.drift.x) < 0.05f);
            JAGE_CHECK(!wet(x, edge) && !wet(x, edge + 0.05f));
        }
        const auto dry = wa::dry_volumes(world);
        if (outlet == wa::RiverOutlet::Sea) {
            JAGE_CHECK(dry && dry == wa::dry_volumes(world));
            if (!dry) return;
            JAGE_CHECK(dry->contains({0, 6, 19.9f}) && !dry->contains({0, 0, 20}) && !dry->contains({3.1f, 0, 19}));
            // a last band that turns on its right bank has one prism, and the seam is that prism's edge
            wa::FlowField turned;
            if (!wa::decode_flow_field(bytes, turned, error) || turned.sheet.size() < 3) { JAGE_CHECK(false); return; }
            const std::size_t n = turned.sheet.size();
            const wa::Vec3 pivot = turned.sheet[n - 3].right, from = turned.sheet[n - 2].left, above = turned.sheet[n - 3].left;
            for (const std::size_t k : {n - 2, n - 1}) { turned.sheet[k].right.x = pivot.x; turned.sheet[k].right.z = pivot.z; }
            if (!wa::set_flow_field(world, body, std::move(turned))) { JAGE_CHECK(false); return; }
            float nx = from.z - pivot.z, nz = pivot.x - from.x;
            const float length = std::sqrt(nx * nx + nz * nz), side = nx * (above.x - from.x) + nz * (above.z - from.z) < 0 ? -1.0f : 1.0f;
            nx *= side / length;
            nz *= side / length;
            const auto beside = [&](float into) { return wa::Vec3{(from.x + pivot.x) / 2 + nx * into, 0, (from.z + pivot.z) / 2 + nz * into}; };
            const auto slanted = wa::dry_volumes(world);
            JAGE_CHECK(slanted && slanted->contains(beside(0.05f)) && !slanted->contains(beside(0.0003f)) && !slanted->contains(beside(-0.05f)));
        } else JAGE_CHECK(!dry);
        wa::clear_flow_field(world, body);
        JAGE_CHECK(!wa::dry_volumes(world));
    }
    // a slanted seam stays the sea's when a volume kilometres away makes the index wide: no point half a millimetre inside it is dry
    std::vector<wa::RiverSection> sections{{{-3, 3, 0}, {3, 3, 0}}, {{-3, 3, 15}, {3, 3, 15}},
        {{-3, 3, 20}, {3, 3, 20}}, {{-3, 0, 20}, {3, 0, 20}, wa::RiverStep{{0, 3, 20}, {0, 0, 20}, 6, 3}}};
    wa::RiverCurrent river;
    input.outlet = wa::RiverOutlet::Sea;
    input.drift = {};
    if (!wa::fit_mouth(sections, {-3, 0, 18}, {3, 0, 22}, error) || !wa::river_current(sections, input, river, error)) { JAGE_CHECK(false); return; }
    const auto far = world.create<Transform, wa::WaterExcluder>();
    world.get<Transform>(far)->position = {-8363, 0, -8363};
    if (!wa::set_flow_field(world, body, std::move(river.field))) { JAGE_CHECK(false); return; }
    const auto wide = wa::dry_volumes(world);
    if (!wide) { JAGE_CHECK(false); return; }
    int at_seam = 0, inside = 0;
    for (float x = -2.9f; x < 2.95f; x += 0.1f) {
        if (wide->contains({x, 0, 20 + 2 * x / 3 - 0.0006f})) ++at_seam;
        if (wide->contains({x, 0, 20 + 2 * x / 3 - 0.06f})) ++inside;
    }
    std::printf("    an index of 8.4 km: %d of 59 points half a millimetre inside the seam are dry, %d of those 5 cm inside\n", at_seam, inside);
    JAGE_CHECK(wide->contains({-8363, 0, -8363}) && at_seam == 0 && inside == 59);
}

// Bug: a sample of a baked river tested every band of its sheet, 16 us a point on 2 km. A river ten times as long costs a point no
// more band tests, in the water and beside it, and every answer keeps its bits
JAGE_TEST(river_current, a_long_river_costs_a_sample_no_more_than_a_short_one) {
    namespace sp = jage::spline;
    std::uint64_t most[2] = {}, bands_of[2] = {};
    for (int run = 0; run < 2; ++run) {
        const int length = run == 0 ? 2000 : 200;
        e::World world;
        wa::link_water_components();
        sp::link_spline_components();
        const auto body = world.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
        world.get<wa::Water>(body)->kind = wa::WaterKind::River;
        std::vector<wa::RiverSection> sections;
        const auto middle = [](float z) { return 40 * std::sin(z / 90); };
        for (int i = 0; i <= length; i += 4) {
            const float z = static_cast<float>(i), y = -0.01f * z;
            sections.push_back({{middle(z) - 4, y, z}, {middle(z) + 4, y, z}});
        }
        wa::RiverInput input;
        input.cell = 2;
        input.depth = 2;
        input.fit_sheet = true;
        input.outlet = wa::RiverOutlet::River;
        std::string error;
        wa::RiverCurrent river;
        if (!wa::river_current(sections, input, river, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
        bands_of[run] = river.field.sheet.size();
        if (!wa::set_flow_field(world, body, std::move(river.field))) { JAGE_CHECK(false); return; }
        int wet = 0, dry = 0;
        std::uint64_t answers[2] = {}, every = 0;
        for (const bool skip : {true, false}) {
            wa::detail::skip_sheet_reaches(skip);
            for (int i = 4; i < length - 4; ++i) {
                const float z = static_cast<float>(i) + 0.37f;
                for (const float aside : {0.0f, 3.5f, 6.0f, 30.0f}) {
                    wa::SurfaceSample hit;
                    const std::uint64_t before = wa::detail::sheet_bands_tested();
                    const bool found = wa::sample_water(world, {middle(z) + aside, -0.01f * z - 0.5f, z}, 0, 30, hit) && hit.surface == body;
                    const std::uint64_t tested = wa::detail::sheet_bands_tested() - before;
                    if (skip) { most[run] = std::max(most[run], tested); ++(found ? wet : dry); }
                    else every = std::max(every, tested);
                    const float answer[8] = {found ? 1.0f : 0.0f, hit.height, hit.normal.x, hit.normal.y, hit.normal.z, hit.velocity.x, hit.velocity.y, hit.velocity.z};
                    answers[skip ? 0 : 1] = jage::core::xxh64(answer, sizeof answer, answers[skip ? 0 : 1]);
                }
            }
        }
        wa::detail::skip_sheet_reaches(true);
        std::printf("    %d m, %llu bands: %d points in the water and %d beside it, at most %llu bands tested for one, %llu without the rectangles\n", length,
                    static_cast<unsigned long long>(bands_of[run]), wet, dry, static_cast<unsigned long long>(most[run]), static_cast<unsigned long long>(every));
        JAGE_CHECK(wet >= 2 * (length - 8) && dry >= length - 8 && every + 1 == bands_of[run] && answers[0] == answers[1]);
    }
    JAGE_CHECK(bands_of[0] > 2000 && bands_of[1] < 300 && most[0] <= 4 * wa::detail::kReachBands && most[0] <= most[1] + wa::detail::kReachBands);
}

JAGE_TEST(river_current, a_swimmer_feels_the_narrows_and_the_pool) {
    namespace sp = jage::spline;
    e::World world;
    wa::link_water_components();
    sp::link_spline_components();
    const auto body = world.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    auto& line = *world.get<sp::Spline>(body);
    line.points.clear();
    line.tension = 0;
    auto& sweep = *world.get<sp::SplineSweep>(body);
    for (int i = 0; i < 7; ++i) {
        line.points.push_back({0, 0, static_cast<float>(i * 10)});
        sweep.widths.push_back(i == 2 || i == 3 ? 4.0f : 10.0f);
    }
    world.get<wa::Water>(body)->kind = wa::WaterKind::River;
    world.get<wa::Water>(body)->flow_speed = 2;
    std::vector<wa::RiverSection> sections;
    for (std::size_t i = 0; i < 7; ++i) {
        const float half = sweep.widths[static_cast<std::uint32_t>(i)] * 0.5f;
        const float z = static_cast<float>(i * 10);
        sections.push_back({{-half, 0, z}, {half, 0, z}});
    }
    wa::RiverCurrent river;
    wa::RiverInput input;
    input.cell = 0.25f;
    input.speed = 2;
    input.depth = 2;
    input.wet_depth = [](wa::Vec3 p, float) { return p.z > 50 ? 8.0f : 2.0f; };
    std::string error;
    if (!wa::river_current(sections, input, river, error) || !wa::set_flow_field(world, body, std::move(river.field))) { JAGE_CHECK(false); return; }
    const auto sample = [&](float x, float z) {
        wa::SurfaceSample hit;
        JAGE_CHECK(wa::sample_water(world, {x, -0.5f, z}, 30, 30, hit) && hit.surface == body);
        return hit.velocity.z;
    };
    const float run = sample(0, 5), side = sample(4.5f, 5), narrows = sample(0, 25), pool = sample(0, 55);
    std::printf("    sampler run %.3f, bank %.3f, narrows %.3f, pool %.3f m/s\n", static_cast<double>(run), static_cast<double>(side),
                static_cast<double>(narrows), static_cast<double>(pool));
    JAGE_CHECK(run > 1 && side < run * 0.4f && narrows > 1.4f * run && pool < 0.65f * run);
}

namespace {
e::Entity reach(e::World& w, wa::Vec3 a, wa::Vec3 b, float depth = 2) {
    namespace sp = jage::spline;
    wa::link_water_components();
    sp::link_spline_components();
    const auto body = w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    auto& line = *w.get<sp::Spline>(body);
    line.points.clear();
    line.points.push_back(a);
    line.points.push_back(b);
    auto& sweep = *w.get<sp::SplineSweep>(body);
    sweep.profile.clear();
    sweep.profile.push_back({-10, 0});
    sweep.profile.push_back({10, 0});
    w.get<wa::Water>(body)->kind = wa::WaterKind::River;
    w.get<wa::Water>(body)->depth = depth;
    return body;
}
}  // namespace

JAGE_TEST(river, both_caps_stop_the_sampler_the_wake_and_the_rain) {
    e::World w;
    const auto river = reach(w, {0, 10, 0}, {0, 10, -20});
    wa::SurfaceSample hit;
    const auto wet = [&](float x, float z) { return wa::sample_water(w, {x, 9, z}, 600, 60, hit); };
    JAGE_CHECK(!wet(0, -500));
    for (float x : {-9.99f, 0.0f, 9.99f}) {
        JAGE_CHECK(wet(x, 0) && wet(x, -20) && hit.surface == river && hit.height == 10);
        JAGE_CHECK(!wet(x, 0.001f) && !wet(x, -20.001f));
    }
    jage::core::Vec3d drops[] = {{0, 9, -500}, {3, 9, -10}};
    std::uint8_t lifted[2]{};
    wa::detail::lift_onto_bodies(w, {0, -1, 0}, drops, lifted);
    JAGE_CHECK(!lifted[0] && drops[0].y == 9 && lifted[1] && drops[1].y == 10);
    const auto boat = w.create<Transform, wa::WakeEmitter>();
    w.get<Transform>(boat)->position = {0, 9, -500};
    jage::sim::Simulation sim(w, 60);
    (void)sim.run(1);
    w.get<Transform>(boat)->position.z = -501;
    (void)sim.run(1);
    const auto tracks = wa::wakes(w);
    JAGE_CHECK(tracks.size() == 1 && !tracks[0].samples.empty() && tracks[0].samples.front().speed == 0 && tracks[0].samples.front().propeller == 0);
    w.set_enabled(river, false);
    JAGE_CHECK(!wet(0, -10));
    w.set_enabled(river, true);
    w.get<Transform>(river)->position.x = 5000;
    JAGE_CHECK(!wet(0, -10) && wet(5000, -10));
}

JAGE_TEST(river, forty_reaches_meet_without_a_step_and_only_neighbours_are_searched) {
    e::World w;
    const auto point = [](int i) { return wa::Vec3{i % 2 ? 48.0f : 0.0f, 10, static_cast<float>(-128 * i)}; };
    std::vector<e::Entity> chain;
    for (int i = 0; i < 40; ++i) chain.push_back(reach(w, point(i), point(i + 1)));
    wa::SurfaceSample warm;
    JAGE_CHECK(wa::sample_water(w, point(1), 600, 60, warm));
    jage::test_alloc::start();
    const bool found = wa::sample_water(w, point(1), 600, 60, warm);
    const auto allocations = jage::test_alloc::stop();
    JAGE_CHECK(found && (!jage::test_alloc::counts() || allocations.thread_count == 0));
    for (std::size_t i = 1; i < chain.size(); ++i) {
        const auto p0 = point(static_cast<int>(i));
        wa::SurfaceSample a, b, joint;
        const auto before = wa::detail::rivers_tested();
        JAGE_CHECK(wa::sample_water(w, p0, 600, 60, joint) && joint.surface == chain[i - 1]);
        JAGE_CHECK(wa::detail::rivers_tested() - before == 2);
        JAGE_CHECK(wa::sample_water(w, {p0.x, 9, p0.z + 0.01f}, 600, 60, a) && a.surface == chain[i - 1]);
        JAGE_CHECK(wa::sample_water(w, {p0.x, 9, p0.z - 0.01f}, 600, 60, b) && b.surface == chain[i]);
        JAGE_CHECK(std::fabs(a.height - b.height) < 0.01f && std::fabs(a.height - joint.height) < 0.01f);
    }
    wa::SurfaceSample hit;
    const auto before = wa::detail::rivers_tested();
    JAGE_CHECK(!wa::sample_water(w, {48, 9, -8000}, 600, 60, hit) && wa::detail::rivers_tested() == before);
}

JAGE_TEST(river, an_unrelated_pose_leaves_a_warm_river_over_the_sea_allocation_free) {
    e::World w;
    const auto body = reach(w, {0, 10, 0}, {0, 10, -20});
    const auto sea = w.create<Transform, wa::Ocean>();
    w.get<Transform>(sea)->position.y = -100;
    const auto eye = w.create<Transform>();
    wa::SurfaceSample first, second;
    JAGE_CHECK(wa::sample_water(w, {0, 9, -10}, 300, 60, first) && first.surface == body);
    w.get<Transform>(eye)->position.x = 10000;
    jage::test_alloc::start();
    const bool wet = wa::sample_water(w, {0, 9, -10}, 300, 60, second);
    const auto allocations = jage::test_alloc::stop();
    JAGE_CHECK(wet && second.surface == body && first.height == second.height && first.velocity.z == second.velocity.z);
    JAGE_CHECK(!jage::test_alloc::counts() || allocations.thread_count == 0);
    w.get<Transform>(sea)->position.y = 100;
    JAGE_CHECK(wa::sample_water(w, {0, 9, -10}, 300, 60, second) && second.surface == sea);
}

JAGE_TEST(river, the_nearest_covering_reach_wins_in_both_orders) {
    for (bool reverse : {false, true}) {
        e::World w;
        const auto add = [&](float h) { return reach(w, {0, h, 0}, {0, h, -20}, 5); };
        const auto a = add(reverse ? 10.0f : 12.0f), b = add(reverse ? 12.0f : 10.0f);
        const auto low = reverse ? a : b, high = reverse ? b : a;
        wa::SurfaceSample hit;
        const auto at = [&](float y) { return wa::sample_water(w, {0, y, -10}, 600, 60, hit); };
        JAGE_CHECK(at(9) && hit.surface == low && at(10) && hit.surface == low);
        JAGE_CHECK(at(10.01f) && hit.surface == high && at(15) && hit.surface == high);
        w.get<wa::Water>(high)->depth = 1;
        JAGE_CHECK(at(10.5f) && hit.surface == low && at(11) && hit.surface == high);
        JAGE_CHECK(!at(4.99f));
        wa::FlowField sheet{{-4, -20}, {4, 0}, 1, 1, {{2, 1, 0}}};
        sheet.sheet = {{{-4, 10, 0}, {4, 10, 0}, 1, 0}, {{-4, 10, -12}, {4, 10, -12}, 1, 0}};
        JAGE_CHECK(wa::set_flow_field(w, low, std::move(sheet)));
        JAGE_CHECK(at(9) && hit.surface == low && hit.velocity.x == 2 && !at(8.99f));
        jage::core::Vec3d rain[] = {{0, 9, -15}};
        std::uint8_t lifted[1]{};
        wa::detail::lift_onto_bodies(w, {0, -1, 0}, rain, lifted);
        JAGE_CHECK(!lifted[0]);
        wa::clear_flow_field(w, low);
        JAGE_CHECK(at(8.99f) && hit.surface == low);
    }
}

JAGE_TEST(river, the_ribbon_carries_the_flow_along_the_curve) {
    e::World w;
    wa::link_water_components();
    jage::spline::link_spline_components();
    const e::Entity river = w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    w.get<Transform>(river)->position = {0, 5, 0};
    jage::spline::Spline& s = *w.get<jage::spline::Spline>(river);
    s.points.clear();
    for (const jage::schema::Vec3 p : {jage::schema::Vec3{0, 0, 0}, jage::schema::Vec3{0, 0, 40}, jage::schema::Vec3{40, 0, 80}}) s.points.push_back(p);
    jage::spline::SplineSweep& sweep = *w.get<jage::spline::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-4, 0});
    sweep.profile.push_back(jage::schema::Vec2{4, 0});
    w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    w.get<wa::Water>(river)->flow_speed = 2;
    wa::SurfaceSample a, b, out;
    const bool in_a = wa::sample_water(w, {1, 4.5f, 10}, 30, 30, a);
    const bool in_b = wa::sample_water(w, {38, 4.5f, 78}, 30, 30, b);
    const bool outside = wa::sample_water(w, {9, 4.5f, 10}, 30, 30, out);
    std::printf("upstream height %.3f flow %.2f %.2f %.2f, downstream flow %.2f %.2f %.2f, outside %d\n", static_cast<double>(a.height), static_cast<double>(a.velocity.x), static_cast<double>(a.velocity.y),
                static_cast<double>(a.velocity.z), static_cast<double>(b.velocity.x), static_cast<double>(b.velocity.y), static_cast<double>(b.velocity.z), static_cast<int>(outside));
    JAGE_CHECK(in_a && in_b && !outside);
    JAGE_CHECK(std::fabs(a.height - 5.0f) < 1e-3f && a.velocity.z > 1.9f && std::fabs(std::sqrt(a.velocity.x * a.velocity.x + a.velocity.z * a.velocity.z) - 2.0f) < 0.05f);
    // after the bend the water runs towards +x and +z
    JAGE_CHECK(b.velocity.x > 1.0f && b.velocity.z > 0.5f && std::fabs(std::sqrt(b.velocity.x * b.velocity.x + b.velocity.z * b.velocity.z) - 2.0f) < 0.05f);
    // widths of 8, 24 and 24 m make the river 11.6 m wide 9 m downstream: 4.9 m from the curve is water there, 6.9 m is not
    JAGE_CHECK(!wa::sample_water(w, {4, 4.5f, 10}, 30, 30, out));
    for (const float width : {8.0f, 24.0f, 24.0f}) w.get<jage::spline::SplineSweep>(river)->widths.push_back(width);
    JAGE_CHECK(wa::sample_water(w, {4, 4.5f, 10}, 30, 30, out) && !wa::sample_water(w, {6, 4.5f, 10}, 30, 30, out));
    JAGE_CHECK(wa::set_flow_field(w, river, {{-5, 0}, {5, 20}, 1, 1, {{-2, 4, 0}}}));
    JAGE_CHECK(wa::sample_water(w, {0, 4.5f, 10}, 30, 30, out) && out.velocity.x == -2 && out.velocity.z == 4);
    JAGE_CHECK(wa::sample_water(w, {38, 4.5f, 78}, 30, 30, out) && out.velocity.x == b.velocity.x && out.velocity.z == b.velocity.z);
    jage::spline::release(w);
}

JAGE_TEST(flow_field, a_single_worker_never_reads_an_asset_on_the_calling_thread) {
    const jage::jobs::ScopedStart own(1);
    const auto frame = jage::platform::current_thread_id();
    auto thread = std::make_shared<std::atomic<std::uint64_t>>(0);
    wa::detail::prepare_water_asset(false, [thread](std::string&) {
        thread->store(jage::platform::current_thread_id());
        return true;
    });
    for (const jage::test::HangDeadline wait; !thread->load() && wait.open();) jage::platform::sleep_ns(1000000);
    JAGE_CHECK(thread->load() && thread->load() != frame);
}

namespace {
std::vector<std::uint8_t> riffle() {
    return {
        'J', 'A', 'G', 'E', 'F', 'L', 'O', 'W', 3, 0, 0, 0, 1, 0, 0, 0,
        1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 128, 63,
        0, 0, 128, 63, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 64, 0, 0, 128, 191, 0, 0, 0, 63, 201};
}
}  // namespace

JAGE_TEST(flow_field, white_water_needs_no_drop_and_the_drop_count_is_at_byte_52) {
    auto bytes = riffle();
    wa::FlowField f;
    std::string error;
    if (!wa::decode_flow_field(bytes, f, error)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(f.cells.size() == 1 && f.cells[0].vx == 2 && f.cells[0].vz == -1 && f.cells[0].turbulence == 0.5f);
    JAGE_CHECK(f.drops.empty() && f.white_water.size() == 1 && f.white_water[0] == 201);
    std::vector<std::uint8_t> saved;
    JAGE_CHECK(wa::encode_flow_field(f, saved, error) && saved == bytes);
    bytes[44] = 0;
    bytes[52] = 1;
    JAGE_CHECK(!wa::decode_flow_field(bytes, f, error) && f.white_water.size() == 1 && f.white_water[0] == 201);
    JAGE_CHECK(error == "JAGEFLOW drop count at byte 52 requires 1 record of 44 bytes at byte 76, found 1 byte, missing 1 record");
    bytes = riffle();
    bytes[8] = 2;
    bytes.erase(bytes.begin() + 56, bytes.begin() + 64);
    JAGE_CHECK(wa::decode_flow_field(bytes, f, error) && f.white_water.size() == 1 && f.drops.empty());
    bytes[8] = 1;
    bytes.erase(bytes.begin() + 36, bytes.begin() + 56);
    bytes.pop_back();
    JAGE_CHECK(wa::decode_flow_field(bytes, f, error) && f.white_water.empty() && f.cells.size() == 1 && f.cells[0].vx == 2);
}

JAGE_TEST(flow_field, refusals_identify_the_header_field_or_incomplete_list) {
    const auto refuse = [](std::size_t at, std::uint32_t value, std::size_t length, const char* sentence) {
        auto bytes = riffle();
        std::memcpy(bytes.data() + at, &value, sizeof value);
        bytes.resize(length);
        std::string error;
        wa::FlowField f;
        JAGE_CHECK(!wa::decode_flow_field(bytes, f, error) && error == sentence);
    };
    refuse(0, 0, 77, "JAGEFLOW magic at byte 0 is 0, expected 74");
    refuse(8, 4, 77, "JAGEFLOW version at byte 8 is 4, expected 1 to 3");
    refuse(12, 0, 77, "JAGEFLOW width at byte 12 is 0, expected 1 to 1024");
    refuse(16, 1025, 77, "JAGEFLOW height at byte 16 is 1025, expected 1 to 1024");
    refuse(28, 0, 77, "JAGEFLOW X bounds at bytes 20 and 28 are 0 and 0, expected a finite positive span");
    refuse(32, 0, 77, "JAGEFLOW Z bounds at bytes 24 and 32 are 0 and 0, expected a finite positive span");
    refuse(44, 2, 77, "JAGEFLOW white water flag at byte 44 is 2, expected 0 or 1");
    refuse(48, 4097, 77, "JAGEFLOW stroke count at byte 48 is 4097, expected 0 to 4096");
    refuse(52, 65537, 77, "JAGEFLOW drop count at byte 52 is 65537, expected 0 to 65536");
    refuse(56, 1, 77, "JAGEFLOW band count at byte 56 is 1, expected 0 or 2 to 65536");
    refuse(60, 2, 77, "JAGEFLOW outlet at byte 60 is 2, expected 0 without bands");
    refuse(60, 0, 62, "JAGEFLOW outlet at byte 60 has 2 bytes, expected 4");
    refuse(60, 0, 75, "JAGEFLOW grid at byte 12 requires 1 record of 12 bytes at byte 64, found 11 bytes, missing 1 record");
    refuse(60, 0, 76, "JAGEFLOW white water flag at byte 44 requires 1 record of 1 byte at byte 76, found 0 bytes, missing 1 record");
    refuse(48, 1, 77, "JAGEFLOW stroke count at byte 48 requires 1 record of 28 bytes at byte 77, found 0 bytes, missing 1 record");
    refuse(56, 2, 109, "JAGEFLOW band count at byte 56 requires 2 records of 32 bytes at byte 77, found 32 bytes, missing 1 record");
    refuse(44, 0, 77, "JAGEFLOW ends at byte 76, found 1 extra byte, expected 0");
    refuse(64, 0x7f800000u, 77, "JAGEFLOW cell[0].vx is infinity, expected finite m/s");
}

JAGE_TEST(flow_field, the_reader_and_writer_explain_the_same_bad_values) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    wa::FlowField f{{0, 0}, {1, 1}, 1, 1, {{1, 2, 0}}};
    f.paint.push_back({{0, 0}, 1, {1, 2, 0}, 1});
    f.drops.push_back({{0, 2, 0}, {0, 1, 0}, 1, 1, 1, {0, 1}});
    f.sheet.resize(2);
    std::vector<std::uint8_t> good;
    std::string error;
    if (!wa::encode_flow_field(f, good, error)) { JAGE_CHECK(false); return; }
    const auto invalid = [&](float& lane, std::size_t offset, float value, const char* sentence) {
        const float was = lane;
        lane = value;
        std::vector<std::uint8_t> bytes;
        error.clear();
        JAGE_CHECK(!wa::encode_flow_field(f, bytes, error) && error == sentence);
        lane = was;
        bytes = good;
        std::memcpy(bytes.data() + offset, &value, sizeof value);
        wa::FlowField read;
        error.clear();
        JAGE_CHECK(!wa::decode_flow_field(bytes, read, error) && error == sentence);
    };
    invalid(f.cells[0].vz, 68, nan, "JAGEFLOW cell[0].vz is NaN, expected finite m/s");
    invalid(f.cells[0].turbulence, 72, nan, "JAGEFLOW cell[0].turbulence is NaN, expected a finite value");
    auto& p0 = f.paint[0];
    invalid(p0.centre.x, 76, nan, "JAGEFLOW stroke[0].x is NaN, expected finite metres");
    invalid(p0.centre.y, 80, nan, "JAGEFLOW stroke[0].z is NaN, expected finite metres");
    invalid(p0.radius, 84, 0, "JAGEFLOW stroke[0].radius is 0, expected over 0 to 10000 metres");
    invalid(p0.current.vx, 88, nan, "JAGEFLOW stroke[0].vx is NaN, expected finite m/s");
    invalid(p0.current.turbulence, 96, 2, "JAGEFLOW stroke[0].turbulence is 2, expected 0 to 1");
    invalid(p0.weight, 100, -1, "JAGEFLOW stroke[0].weight is -1, expected over 0 to 1");
    auto& d = f.drops[0];
    invalid(d.lip.x, 104, nan, "JAGEFLOW drop[0].lip is [NaN,2,0], expected three finite coordinates");
    invalid(d.foot.z, 124, nan, "JAGEFLOW drop[0].foot is [0,1,NaN], expected three finite coordinates");
    invalid(d.width, 128, 0, "JAGEFLOW drop[0].width is 0, expected finite positive metres");
    invalid(d.height, 132, 0, "JAGEFLOW drop[0].height is 0, expected finite positive metres");
    invalid(d.discharge, 136, -1, "JAGEFLOW drop[0].discharge is -1, expected finite nonnegative m3/s");
    invalid(d.velocity.y, 144, nan, "JAGEFLOW drop[0].vz is NaN, expected finite m/s");
    auto& b = f.sheet[0];
    invalid(b.left.x, 148, nan, "JAGEFLOW band[0].left is [NaN,0,0], expected three finite coordinates");
    invalid(b.right.x, 160, nan, "JAGEFLOW band[0].right is [NaN,0,0], expected three finite coordinates");
    invalid(b.depth, 172, -1, "JAGEFLOW band[0].depth is -1, expected finite nonnegative metres");
    invalid(b.fall, 176, -1, "JAGEFLOW band[0].fall is -1, expected finite nonnegative metres");
    f.white_water = {1, 2};
    JAGE_CHECK(!wa::encode_flow_field(f, good, error) && error == "JAGEFLOW white water count is 2, expected 1");
    f.cells.clear();
    JAGE_CHECK(!wa::encode_flow_field(f, good, error) && error == "JAGEFLOW cell count is 0, expected 1");
}

JAGE_TEST(flow_field, paint_and_drop_rows_round_trip_and_short_data_leaves_the_last_field) {
    wa::FlowField field{{0, 0}, {3, 1}, 3, 1, {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}}};
    field.source = 75;
    field.white_water = {0, 178, 0};
    field.drops.push_back({{0, 3, 0}, {1, 1, 0}, 4, 2, 8, {2, 0}});
    std::string error;
    JAGE_CHECK(wa::paint_flow(field, {{1.5f, 0.5f}, 1, {4, 3, 0.5f}, 1}, error));
    JAGE_CHECK(!wa::paint_flow(field, {{0, 0}, -1, {}, 1}, error));
    std::vector<std::uint8_t> bytes, again;
    JAGE_CHECK(wa::encode_flow_field(field, bytes, error));
    wa::FlowField read;
    JAGE_CHECK(wa::decode_flow_field(bytes, read, error));
    JAGE_CHECK(read.source == 75 && read.paint.size() == 1 && read.white_water == field.white_water);
    JAGE_CHECK(read.cells.size() == 3 && read.cells[0].vx == 0 && read.cells[1].vx == 4 && read.cells[2].vx == 2);
    JAGE_CHECK(read.drops.size() == 1 && read.drops[0].foot.y == 1 && read.drops[0].discharge == 8);
    JAGE_CHECK(wa::encode_flow_field(read, again, error) && bytes == again);
    if (bytes.size() < 56) { JAGE_CHECK(false); return; }
    bytes.pop_back();
    JAGE_CHECK(!wa::decode_flow_field(bytes, read, error) && read.source == 75);
    again[55] = 255;
    JAGE_CHECK(!wa::decode_flow_field(again, read, error));
    field.drops.front().width = -1;
    JAGE_CHECK(!wa::encode_flow_field(field, again, error));
}

JAGE_TEST(flow_field, a_stalled_loader_does_not_hold_the_frame_or_erase_the_current) {
    namespace d = jage::water::detail;
    const jage::jobs::ScopedStart workers(2);
    auto old = std::make_shared<d::WaterAsset<int>>(1);
    old->publish(std::make_shared<int>(10));
    auto loading = std::make_shared<d::WaterAsset<int>>(1);
    d::WaterBinding<int> slot;
    slot.bind(old);
    slot.bind(loading);
    const auto frame = jage::platform::current_thread_id();
    auto started = std::make_shared<std::atomic<std::uint64_t>>(0);
    auto allow = std::make_shared<std::atomic<bool>>(false);
    d::prepare_water_asset(false, [loading, started, allow](std::string&) {
        started->store(jage::platform::current_thread_id());
        for (int i = 0; i < 5000 && !allow->load(); ++i) jage::platform::sleep_ns(1000000);
        loading->publish(std::make_shared<int>(20));
        return true;
    });
    for (const jage::test::HangDeadline wait; !started->load() && wait.open();) jage::platform::sleep_ns(1000000);
    JAGE_CHECK(started->load() && started->load() != frame);
    JAGE_CHECK(!loading->read() && slot.read(1) == old->read());
    const auto runtime = std::make_shared<int>(30);
    slot.set(runtime);
    allow->store(true);
    for (const jage::test::HangDeadline wait; !loading->read() && wait.open();) jage::platform::sleep_ns(1000000);
    JAGE_CHECK(loading->read() && slot.read(1) == runtime);
    slot.clear();
    JAGE_CHECK(slot.read(1) == loading->read() && !slot.read(2));
}

JAGE_TEST(flow_field, a_current_stays_on_its_lake_across_two_origin_moves) {
    namespace g = jage::core::geo;
    namespace sc = jage::scene;
    e::World w;
    wa::link_water_components();
    const auto lake = w.create<Transform, wa::Water>();
    w.get<wa::Water>(lake)->size = {20, 2, 20};
    const auto origin = w.create<sc::SceneOrigin>();
    const auto authored = g::to_ecef({52, 4, 0});
    w.get<sc::SceneOrigin>(origin)->frame_ecef = w.get<sc::SceneOrigin>(origin)->ecef = {authored.x, authored.y, authored.z};
    sc::OriginWatch move(w);
    (void)move.moved();
    const auto set = [&](float speed) {
        const auto p = w.get_read<Transform>(lake)->position;
        // 3 x 3 cells: the edge fade starts away from a point that is 2 mm off at 34 km
        return wa::set_flow_field(w, lake, {{p.x - 4, p.z - 4}, {p.x + 4, p.z + 4}, 3, 3, std::vector<wa::FlowCell>(9, wa::FlowCell{speed, 1, 0})});
    };
    const auto shift = [&](double longitude, float speed) {
        const auto next = g::to_ecef({52, longitude, 0});
        w.advance_tick();
        w.get<sc::SceneOrigin>(origin)->ecef = {next.x, next.y, next.z};
        if (!move.moved()) return false;
        auto& t = *w.get<Transform>(lake);
        t.position = move.map(t.position);
        t.rotation = move.map_rotation(t.rotation);
        const auto expected = move.map_direction({speed, 0, 1});
        wa::SurfaceSample sample;
        if (!wa::sample_water(w, t.position, 0, 30, sample)) return false;
        std::printf("    current after shift %.6f %.6f, expected %.6f %.6f\n", static_cast<double>(sample.velocity.x), static_cast<double>(sample.velocity.z),
                    static_cast<double>(expected.x), static_cast<double>(expected.z));
        return std::fabs(sample.velocity.x - expected.x) < 1e-5f && std::fabs(sample.velocity.z - expected.z) < 1e-5f;
    };
    JAGE_CHECK(set(4) && shift(4.5, 4));
    JAGE_CHECK(set(7) && shift(4, 7));
}

// A Flat world's axes stand everywhere the same: its field moves by the origin's metres alone, about zero and far out.
JAGE_TEST(flow_field, a_current_stays_on_its_lake_across_a_flat_origin_move) {
    namespace sc = jage::scene;
    for (const double out : {0.0, 700'000.0}) {
        e::World w;
        wa::link_water_components();
        const auto lake = w.create<Transform, wa::Water>();
        w.get<wa::Water>(lake)->size = {20, 2, 20};
        const auto origin = w.create<sc::SceneOrigin>();
        w.get<sc::SceneOrigin>(origin)->space = sc::WorldSpace::Flat;
        w.get<sc::SceneOrigin>(origin)->ecef = {out, 0, out};
        sc::OriginWatch move(w);
        (void)move.moved();
        JAGE_CHECK(wa::set_flow_field(w, lake, {{-4, -4}, {4, 4}, 3, 3, std::vector<wa::FlowCell>(9, wa::FlowCell{4, 1, 0})}));
        w.advance_tick();
        w.get<sc::SceneOrigin>(origin)->ecef = {out + 1024, 32, out - 512};
        JAGE_CHECK(move.moved());
        auto& t = *w.get<Transform>(lake);
        t.position = move.map(t.position);
        wa::SurfaceSample sample;
        JAGE_CHECK(wa::sample_water(w, t.position, 0, 30, sample));
        std::printf("    %.0f m out, current after the move %.6f %.6f\n", out, static_cast<double>(sample.velocity.x), static_cast<double>(sample.velocity.z));
        JAGE_CHECK(std::fabs(sample.velocity.x - 4) < 1e-5f && std::fabs(sample.velocity.z - 1) < 1e-5f);
    }
}

JAGE_TEST(flow_field, the_sampler_reads_cell_centres_and_fades_back_to_the_lake_at_the_edges) {
    e::World w;
    wa::link_water_components();
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<wa::Water>(lake)->size = {20, 2, 20};
    w.get<wa::Water>(lake)->flow = {2, -2};
    const wa::FlowField field{{-4, -4}, {4, 4}, 2, 2, {{4, 2, 0}, {8, 2, 0}, {4, 6, 0}, {8, 6, 0}}};
    JAGE_CHECK(wa::set_flow_field(w, lake, field));
    const auto check = [&](float x, float z, float vx, float vz) {
        wa::SurfaceSample sample;
        return wa::sample_water(w, {x, 0, z}, 30, 30, sample) && sample.velocity.x == vx && sample.velocity.z == vz;
    };
    JAGE_CHECK(check(-2, -2, 4, 2) && check(2, 2, 8, 6));
    JAGE_CHECK(check(0, 0, 6, 4));
    JAGE_CHECK(check(-3, -2, 3, 0) && check(-3, -3, 2.5f, -1));
    JAGE_CHECK(check(4, 0, 2, -2) && check(5, 0, 2, -2));
    wa::clear_flow_field(w, lake);
    JAGE_CHECK(check(0, 0, 2, -2));
}


namespace {
int g_flow_errors = 0;
void count_flow_errors(const jage::core::Diagnostic& d, void*) { if (d.severity == jage::core::Severity::Error && d.subsystem == "water") ++g_flow_errors; }
}  // namespace

// Acceptance: a flow field beside a Water entity: refused when invalid, a generation per set, gone when cleared or
// with its entity; the surface time is set, read and cleared
JAGE_TEST(flow_field, a_field_is_kept_beside_its_water_and_checked) {
    e::World w;
    wa::link_water_components();
    const e::Entity lake = w.create<Transform, wa::Water>(), bare = w.create<Transform>();
    wa::FlowField f;
    f.min = {-10, -5};
    f.max = {10, 5};
    f.width = 4;
    f.height = 2;
    f.cells.assign(8, wa::FlowCell{1, 0, 2});
    jage::core::set_diagnostic_sink(&count_flow_errors, nullptr);
    g_flow_errors = 0;
    JAGE_CHECK(!wa::set_flow_field(w, bare, f));
    wa::FlowField empty = f;
    empty.max.x = empty.min.x;
    JAGE_CHECK(!wa::set_flow_field(w, lake, empty));
    wa::FlowField short_field = f;
    short_field.cells.pop_back();
    JAGE_CHECK(!wa::set_flow_field(w, lake, short_field));
    wa::FlowField nan = f;
    nan.cells[3].vz = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(!wa::set_flow_field(w, lake, nan));
    JAGE_CHECK(g_flow_errors == 4 && wa::flow_field(w, lake) == nullptr);
    JAGE_CHECK(wa::set_flow_field(w, lake, f));
    const auto first = wa::flow_field(w, lake);
    JAGE_CHECK(first != nullptr && first->field.cells[0].turbulence == 1.0f && first->field.width == 4);
    JAGE_CHECK(wa::set_flow_field(w, lake, f) && wa::flow_field(w, lake)->generation > first->generation);
    wa::clear_flow_field(w, lake);
    JAGE_CHECK(wa::flow_field(w, lake) == nullptr);
    JAGE_CHECK(wa::set_flow_field(w, lake, f));
    w.destroy(lake);
    JAGE_CHECK(wa::flow_field(w, lake) == nullptr && g_flow_errors == 4);
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    double seconds = -1;
    JAGE_CHECK(!wa::surface_time(w, seconds));
    wa::set_surface_time(w, 12.5);
    JAGE_CHECK(wa::surface_time(w, seconds) && seconds == 12.5);
    wa::clear_surface_time(w);
    JAGE_CHECK(!wa::surface_time(w, seconds));
}

JAGE_TEST(flow_field, uniform_flow_history_rewinds_settles_and_prunes) {
    // inactive until flow changes, continuous across changes, exact regardless of sampling rate
    wa::UniformFlowHistory h_dense, h_sparse;
    h_dense.observe(40.0, {1.5f, 0.0f});
    JAGE_CHECK(!h_dense.evaluate(41.3, 4.0f).active);
    h_sparse.observe(40.0, {1.5f, 0.0f});
    for (int step = 1; step <= 168; ++step) {
        const double t = 40.0 + step / 60.0;
        const wa::Vec2 v = step < 78 ? wa::Vec2{1.5f, 0.0f} : step < 126 ? wa::Vec2{-1.0f, 1.5f} : wa::Vec2{0.4f, -1.2f};
        h_dense.observe(t, v);
    }
    h_sparse.observe(40.0 + 78 / 60.0, {-1.0f, 1.5f});
    const wa::UniformFlowDrift at_change = h_sparse.evaluate(40.0 + 78 / 60.0, 4.0f);
    // at 41.3 s with cycle 4.0 s: p0 = 0.325 (age 1.3 s), p1 = 0.825 (age 3.3 s), velocity before change was (1.5, 0)
    JAGE_CHECK(at_change.active && std::fabs(at_change.offset0.x + 1.95f) < 1e-5f && std::fabs(at_change.offset0.y) < 1e-5f);
    JAGE_CHECK(std::fabs(at_change.offset1.x - (-4.95f + 0.37f)) < 1e-5f && std::fabs(at_change.offset1.y - 0.61f) < 1e-5f);
    h_sparse.observe(40.0 + 126 / 60.0, {0.4f, -1.2f});
    const wa::UniformFlowDrift d_dense = h_dense.evaluate(40.0 + 168 / 60.0, 4.0f), d_sparse = h_sparse.evaluate(40.0 + 168 / 60.0, 4.0f);
    JAGE_CHECK(d_dense.active && d_sparse.active && d_dense.offset0.x == d_sparse.offset0.x && d_dense.offset0.y == d_sparse.offset0.y &&
               d_dense.offset1.x == d_sparse.offset1.x && d_dense.offset1.y == d_sparse.offset1.y && d_dense.blend == d_sparse.blend);
    // equal-time overwrite back to the preceding velocity pops the no-op entry instead of leaving drift active
    wa::UniformFlowHistory h_noop;
    h_noop.observe(40.0, {1.5f, 0.0f});
    h_noop.observe(41.3, {-1.0f, 1.5f});
    h_noop.observe(41.3, {1.5f, 0.0f});
    JAGE_CHECK(h_noop.changes.empty() && !h_noop.evaluate(41.3, 4.0f).active);
    // equal-time overwrite after rewind back to the initial velocity also pops the no-op entry
    h_noop.observe(41.3, {-1.0f, 1.5f});
    h_noop.observe(42.1, {0.4f, -1.2f});
    h_noop.observe(41.3, {1.5f, 0.0f});
    JAGE_CHECK(h_noop.changes.empty() && !h_noop.evaluate(41.3, 4.0f).active);
    // multi-entry equal-time revert pops the second entry so settling follows the remaining earlier change
    h_noop.observe(41.3, {-1.0f, 1.5f});
    h_noop.observe(42.1, {0.4f, -1.2f});
    h_noop.observe(42.1, {-1.0f, 1.5f});
    JAGE_CHECK(h_noop.changes.size() == 1 && h_noop.changes.back().time == 41.3 && !h_noop.evaluate(44.0, 4.0f).active);
    // rewind drops stored future changes so a differing timeline never adds phantom drift on jump forward
    wa::UniformFlowHistory h_rewind;
    h_rewind.observe(40.0, {1.5f, 0.0f});
    h_rewind.observe(41.3, {-1.0f, 1.5f});
    h_rewind.observe(42.1, {1.5f, 0.0f});
    h_rewind.observe(40.5, {1.5f, 0.0f});
    JAGE_CHECK(h_rewind.changes.empty());
    h_rewind.observe(41.8, {1.5f, 0.0f});
    const wa::UniformFlowDrift d_after_keep = h_rewind.evaluate(41.8, 4.0f);
    JAGE_CHECK(!d_after_keep.active);
    // rewind with a differing flow then jump forward matches a fresh history that never saw the discarded future
    h_rewind.observe(40.0, {1.5f, 0.0f});
    h_rewind.observe(41.3, {-1.0f, 1.5f});
    h_rewind.observe(40.5, {0.2f, 0.8f});
    h_rewind.observe(41.8, {0.2f, 0.8f});
    wa::UniformFlowHistory h_fresh;
    h_fresh.observe(40.0, {1.5f, 0.0f});
    h_fresh.observe(40.5, {0.2f, 0.8f});
    h_fresh.observe(41.8, {0.2f, 0.8f});
    const wa::UniformFlowDrift d_rw_diff = h_rewind.evaluate(41.8, 4.0f), d_fresh = h_fresh.evaluate(41.8, 4.0f);
    JAGE_CHECK(d_rw_diff.active && d_fresh.active && d_rw_diff.offset0.x == d_fresh.offset0.x && d_rw_diff.offset0.y == d_fresh.offset0.y &&
               d_rw_diff.offset1.x == d_fresh.offset1.x && d_rw_diff.offset1.y == d_fresh.offset1.y && d_rw_diff.blend == d_fresh.blend);
    // once every recorded change lies at or before both phase resets, active clears so material uploads stop
    JAGE_CHECK(!h_fresh.evaluate(46.5, 4.0f).active);
    // rewind limit 1: rewinding before the first observed frame integrates `initial` back to the phase reset
    wa::UniformFlowHistory h_before;
    h_before.observe(40.0, {1.5f, 0.0f});
    h_before.observe(30.5, {-0.5f, 0.25f});
    const wa::UniformFlowDrift d_before = h_before.evaluate(30.5, 4.0f);
    JAGE_CHECK(d_before.active && std::fabs(d_before.offset0.x + 3.75f) < 1e-5f && std::fabs(d_before.offset0.y) < 1e-5f);
    JAGE_CHECK(std::fabs(d_before.offset1.x - (-0.75f + 0.37f)) < 1e-5f && std::fabs(d_before.offset1.y - 0.61f) < 1e-5f);
    // rewind limit 2: a rewind with no drawn frame at the earlier time retains stale changes vs a straight run until settle
    wa::UniformFlowHistory h_unseen, h_straight;
    h_unseen.observe(40.0, {1.5f, 0.0f});
    h_unseen.observe(41.3, {-1.0f, 1.5f});
    // rewind to 40.5 without drawing, then resume forward with original flow at 41.8
    h_unseen.observe(41.8, {1.5f, 0.0f});
    h_straight.observe(40.0, {1.5f, 0.0f});
    h_straight.observe(41.8, {1.5f, 0.0f});
    JAGE_CHECK(h_unseen.evaluate(41.8, 4.0f).active && !h_straight.evaluate(41.8, 4.0f).active);
    JAGE_CHECK(!h_unseen.evaluate(44.0, 4.0f).active && !h_straight.evaluate(44.0, 4.0f).active);
    // pruning past 128 changes rewrites `initial = changes[drop - 1].velocity` and agrees with an unpruned copy across the boundary
    wa::UniformFlowHistory h_pruned, h_unpruned;
    h_pruned.observe(0.0, {1.0f, 0.0f});
    h_unpruned.started = true;
    h_unpruned.initial = {1.0f, 0.0f};
    for (int i = 1; i <= 140; ++i) {
        const double ti = static_cast<double>(i) * 2.0;
        const wa::Vec2 vi{static_cast<float>(i) * 0.25f, -static_cast<float>(i) * 0.125f};
        h_pruned.observe(ti, vi);
        h_unpruned.changes.push_back({ti, vi});
    }
    JAGE_CHECK(h_pruned.changes.size() <= 128 && !h_pruned.changes.empty());
    const double first_kept = h_pruned.changes.front().time;
    const auto boundary_it = std::lower_bound(h_unpruned.changes.begin(), h_unpruned.changes.end(), first_kept, [](const wa::UniformFlowSegment& s, double x) { return s.time < x; });
    JAGE_CHECK(boundary_it != h_unpruned.changes.begin() && boundary_it != h_unpruned.changes.end());
    const wa::Vec2 expected_initial = std::prev(boundary_it)->velocity;
    JAGE_CHECK(h_pruned.initial.x == expected_initial.x && h_pruned.initial.y == expected_initial.y);
    for (const double eval_t : {280.0, 220.0}) {
        for (const float cyc : {4.0f, 30.0f}) {
            const wa::UniformFlowDrift dp = h_pruned.evaluate(eval_t, cyc), du = h_unpruned.evaluate(eval_t, cyc);
            JAGE_CHECK(dp.active == du.active && dp.offset0.x == du.offset0.x && dp.offset0.y == du.offset0.y &&
                       dp.offset1.x == du.offset1.x && dp.offset1.y == du.offset1.y && dp.blend == du.blend);
        }
    }
    // evaluating right after the kept boundary integrates [r1, first_kept) using `initial = changes[drop - 1].velocity`
    {
        const wa::UniformFlowDrift dp = h_pruned.evaluate(first_kept + 1.0, 4.0f), du = h_unpruned.evaluate(first_kept + 1.0, 4.0f);
        JAGE_CHECK(dp.active && du.active && dp.offset0.x == du.offset0.x && dp.offset0.y == du.offset0.y &&
                   dp.offset1.x == du.offset1.x && dp.offset1.y == du.offset1.y && dp.blend == du.blend);
    }
    // rewinding into [changes[drop - 1].time, changes[drop].time) leaves `initial` matching the unpruned segment
    h_pruned.observe(first_kept - 0.5, expected_initial);
    JAGE_CHECK(h_pruned.changes.empty() && !h_pruned.evaluate(first_kept - 0.5, 4.0f).active);
}

// Flat floating-origin shift by 1 km at 700 km: ocean wave height, weather-zone sea weights, and WakeEmitter tracks stay continuous.
JAGE_TEST(origin_shift, waves_zones_and_wakes_stay_continuous_across_1km_flat_shift) {
    e::World w;
    jage::sim::Simulation sim(w, 60);
    const e::Entity origin_e = w.create<jage::scene::SceneOrigin>();
    jage::scene::SceneOrigin* origin = w.get<jage::scene::SceneOrigin>(origin_e);
    origin->space = jage::scene::WorldSpace::Flat;
    origin->ecef = {700'000.0, 0.0, 700'000.0};

    const e::Entity weather_e = w.create<jage::weather::Weather>();
    w.get<jage::weather::Weather>(weather_e)->preset = jage::weather::WeatherPreset::Clear;
    const e::Entity ocean_e = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(ocean_e)->preset = wa::OceanPreset::Swell;
    w.get<wa::Ocean>(ocean_e)->weather = wa::WeatherLink::Follow;
    const e::Entity zone_e = w.create<jage::scene::WorldPosition, Transform, jage::weather::WeatherZone>();
    w.get<jage::scene::WorldPosition>(zone_e)->ecef = {700'050.0, 0.0, 700'000.0};
    w.get<Transform>(zone_e)->position = {50.0f, 0.0f, 0.0f};
    jage::weather::WeatherZone* wz = w.get<jage::weather::WeatherZone>(zone_e);
    wz->shape = jage::weather::ZoneShape::Sphere;
    wz->radius = 120.0f;
    wz->blend = 30.0f;
    wz->preset = jage::weather::WeatherPreset::Storm;

    // Sample ocean and weather zone at world (700030, 0, 700010), local (30, 0, 10) before the 1 km shift.
    wa::SurfaceSample before{};
    JAGE_CHECK(wa::sample_water(w, {30.0f, 0.0f, 10.0f}, 120, 60, before));
    const wa::SeaPoint sp_before = wa::sea_point(w, 120, 60, {30.0f, 0.0f, 10.0f});
    const jage::weather::ResolvedWeather rw_before = jage::weather::resolve(w, 120, 60, {30.0f, 0.0f, 10.0f});

    // Wake emitter moving east at 12 m/s across a 1 km origin shift.
    const e::Entity boat = w.create<jage::scene::WorldPosition, Transform, wa::WakeEmitter>();
    w.get<jage::scene::WorldPosition>(boat)->ecef = {700'000.0, 0.0, 700'000.0};
    w.get<Transform>(boat)->position = {0.0f, 0.0f, 0.0f};
    for (int k = 0; k < 60; ++k) {
        w.get<jage::scene::WorldPosition>(boat)->ecef.x += 0.2;
        w.get<Transform>(boat)->position.x = static_cast<float>(w.get_read<jage::scene::WorldPosition>(boat)->ecef.x - origin->ecef.x);
        (void)sim.run(1);
    }

    // Shift flat origin +1000 m east; local coordinates move -1000 m.
    origin->ecef.x += 1000.0;
    w.get<Transform>(zone_e)->position.x -= 1000.0f;

    wa::SurfaceSample after{};
    JAGE_CHECK(wa::sample_water(w, {-970.0f, 0.0f, 10.0f}, 120, 60, after));
    const wa::SeaPoint sp_after = wa::sea_point(w, 120, 60, {-970.0f, 0.0f, 10.0f});
    const jage::weather::ResolvedWeather rw_after = jage::weather::resolve(w, 120, 60, {-970.0f, 0.0f, 10.0f});
    wa::SurfaceSample direct{};
    JAGE_CHECK(wa::sample_water_world(w, {700'030.0, 0.0, 700'010.0}, 120, 60, direct));

    JAGE_CHECK(std::fabs(before.height - after.height) < 1e-5f);
    JAGE_CHECK(std::fabs(before.height - direct.height) < 1e-5f);
    JAGE_CHECK(std::fabs(sp_before.surface - sp_after.surface) < 1e-5f);
    JAGE_CHECK(std::fabs(rw_before.wind_speed - rw_after.wind_speed) < 1e-4f);

    // Continue wake emitter for another 30 steps after the 1 km shift: speed stays ~12 m/s (no 60 km/s jump).
    for (int k = 0; k < 30; ++k) {
        w.get<jage::scene::WorldPosition>(boat)->ecef.x += 0.2;
        w.get<Transform>(boat)->position.x = static_cast<float>(w.get_read<jage::scene::WorldPosition>(boat)->ecef.x - origin->ecef.x);
        (void)sim.run(1);
    }
    const std::vector<wa::WakeTrack> tracks = wa::wakes(w);
    JAGE_CHECK(tracks.size() == 1 && tracks[0].samples.size() >= 3);
    for (const wa::WakeSample& s : tracks[0].samples) {
        JAGE_CHECK(s.x >= 699'999.0 && s.x <= 700'050.0);
        JAGE_CHECK(s.speed <= 15.0f);
    }
}
