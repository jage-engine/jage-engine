// water.shore, the shore surf in WaterSampler (manual 37, "Shore surf"): waves in sets, the clock's ends, floating bodies, changes of
// the ground and of the dry volumes, and what a sample costs.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "surf.hpp"

namespace wa = jage::water;
namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;
using wa::Vec3;

namespace {
constexpr float kWave = 1, kLength = 24, kSpeed = 4, kBand = 14, kReach = 10;
template <class T> void put(T& b, float variation) {
    b.surf_height = kWave; b.surf_wavelength = kLength; b.surf_speed = kSpeed; b.surf_band = kBand; b.surf_reach = kReach;
    b.surf_variation = b.surf_channels = variation;
}
e::Entity slab(e::World& w, Vec3 at, Vec3 size, jage::schema::Quat turn = {0, 0, 0, 1}) {
    const e::Entity b = w.create<Transform, p::Collider>();
    w.get<Transform>(b)->position = at;
    w.get<Transform>(b)->rotation = turn;
    w.get<p::Collider>(b)->shape = p::ShapeKind::Box;
    w.get<p::Collider>(b)->size = size;
    return b;
}
// a beach rising 1 m in 10 along +x through the level at x 0, 320 m along z
e::Entity beach(e::World& w) {
    p::link_physics_components();
    wa::link_water_components();
    const e::Entity field = w.create<Transform, p::Collider>();
    w.get<p::Collider>(field)->shape = p::ShapeKind::Heightfield;
    p::ShapeData d;
    d.samples = 160;
    d.spacing = 2;
    for (int z = 0; z < 160; ++z) for (int x = 0; x < 160; ++x) d.heights.push_back(static_cast<float>(-159 + 2 * x) * 0.1f);
    p::set_shape_data(w, field, d);
    p::sync(w);
    return field;
}
e::Entity lake(e::World& w, float variation) {
    const e::Entity l = w.create<Transform, wa::Water>();
    w.get<Transform>(l)->position = {0, -1, 0};
    w.get<wa::Water>(l)->size = {320, 2, 320};
    put(*w.get<wa::Water>(l), variation);
    return l;
}
e::Entity calm(e::World& w, float variation) {
    const e::Entity o = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(o)->preset = wa::OceanPreset::Calm;
    w.get<wa::Ocean>(o)->weather = wa::WeatherLink::Manual;
    put(*w.get<wa::Ocean>(o), variation);
    return o;
}
double height(e::World& w, double seconds, Vec3 at) {
    wa::set_surface_time(w, seconds);
    wa::SurfaceSample s;
    return wa::sample_water(w, at, 600, 60, s) ? static_cast<double>(s.height) : -100.0;
}
}  // namespace

// Waves come in sets: at a point in the breaking band waves crest at different heights and intervals, and the intervals repeat after eight
// waves; without variation all are alike. Nothing jumps where the sets start over and where the clock's 256 s end.
JAGE_TEST(shore, waves_come_in_sets_that_repeat_without_a_jump) {
    for (const float variation : {0.0f, 1.0f}) {
        e::World w;
        (void)beach(w);
        (void)lake(w, variation);
        const Vec3 at{-8, 0, 3};
        std::vector<double> crest, when;
        double was = 0, now = 0, widest = 0;
        for (int k = 0; k < 2 * 8 * 6 * 60 + 120; ++k) {
            const double next = height(w, 96.0 + k / 60.0, at);
            if (k > 1 && now > was && now >= next && now > 0.1) { crest.push_back(now); when.push_back(96.0 + (k - 1) / 60.0); }
            if (k > 0) widest = std::max(widest, std::fabs(next - now));
            was = now;
            now = next;
        }
        JAGE_CHECK(crest.size() >= 16);
        if (crest.size() < 16) return;
        const auto [low, high] = std::minmax_element(crest.begin(), crest.begin() + 8);
        double shortest = 1e9, longest = 0, repeat = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            shortest = std::min(shortest, when[i + 1] - when[i]);
            longest = std::max(longest, when[i + 1] - when[i]);
            if (i + 8 < when.size()) repeat = std::max(repeat, std::fabs(when[i + 8] - when[i] - 48.0));
        }
        std::printf("    variation %.0f: %zu crests of %.3f to %.3f m, %.2f to %.2f s apart, eight later within %.3f s; the widest step of a frame %.3f m\n", static_cast<double>(variation), crest.size(), *low, *high,
                    shortest, longest, repeat, widest);
        JAGE_CHECK(variation > 0 ? *high - *low > 0.05 && longest - shortest > 1 : *high - *low < 0.005 && longest - shortest < 0.04);
        JAGE_CHECK(repeat < 0.04);
        for (const double end : {48.0, 256.0, 512.0, 768.0, 65536.0})
            for (float x = -40; x < 9; x += 1.7f) JAGE_CHECK(std::fabs(height(w, end + 0.001, {x, 0, 3}) - height(w, end - 0.001, {x, 0, 3})) < 0.012);
    }
}

// The surface's slope and vertical speed are those of its height
JAGE_TEST(shore, the_normal_and_the_velocity_follow_the_wave) {
    e::World w;
    (void)beach(w);
    (void)lake(w, 1);
    double tilt = 0, speed = 0, steepest = 0;
    int checked = 0;
    for (float x = -30; x < 6; x += 0.73f)
        for (const double t : {100.0, 101.3, 102.9}) {
            const Vec3 at{x, 0, 5.3f};
            wa::set_surface_time(w, t);
            wa::SurfaceSample s;
            JAGE_CHECK(wa::sample_water(w, at, 600, 60, s));
            const double dx = (height(w, t, {x + 0.02f, 0, 5.3f}) - height(w, t, {x - 0.02f, 0, 5.3f})) / 0.04, dt = (height(w, t + 0.005, at) - height(w, t - 0.005, at)) / 0.01;
            const double slope = -static_cast<double>(s.normal.x) / static_cast<double>(s.normal.y);
            steepest = std::max(steepest, std::fabs(dx));
            tilt += std::fabs(slope - dx);
            speed += std::fabs(static_cast<double>(s.velocity.y) - dt);
            ++checked;
        }
    std::printf("    over %d points the slope is within %.4f of the height's on average (steepest %.2f), the speed within %.4f m/s\n", checked, tilt / checked, steepest, speed / checked);
    JAGE_CHECK(tilt / checked < 0.02 && speed / checked < 0.05 && steepest > 0.1);
}

// A crate off the beach rides the surf: with 1 and 4 workers, with the short path and without it, one state; past
// the band and three wavelengths it ends in the state a sea without surf leaves
JAGE_TEST(shore, a_floating_body_rides_the_surf_the_same_on_every_worker_count) {
    const auto run = [](unsigned workers, bool surf, bool short_path, float x, double& span) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(workers);
        wa::buoyancy_short_path(short_path);
        e::World w;
        (void)beach(w);
        const e::Entity o = calm(w, 1);
        if (!surf) w.get<wa::Ocean>(o)->surf_height = 0;
        std::vector<e::Entity> crates;
        for (int i = 0; i < 8; ++i) {
            const e::Entity c = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
            w.get<Transform>(c)->position = {x, 0, static_cast<float>(i) * 6 - 20};
            w.get<p::Collider>(c)->shape = p::ShapeKind::Box;
            w.get<p::Collider>(c)->size = {1, 1, 1};
            w.get<p::RigidBody>(c)->mass = 400;
            w.get<p::RigidBody>(c)->allow_sleep = false;
            for (const float dx : {-0.4f, 0.4f}) for (const float dz : {-0.4f, 0.4f}) w.get<wa::Buoyant>(c)->points.push_back(wa::BuoyancyPoint{{dx, 0, dz}, 0.35f});
            crates.push_back(c);
        }
        std::uint64_t hash = 0;
        double low = 1e9, high = -1e9;
        {
            jage::sim::Simulation sim(w, 60);
            for (int k = 0; k < 900; ++k) {
                (void)sim.run(1);
                if (k < 200) continue;
                const double y = static_cast<double>(w.get_read<Transform>(crates[3])->position.y);
                low = std::min(low, y);
                high = std::max(high, y);
            }
            for (const e::Entity c : crates) { const Transform t = *w.get_read<Transform>(c); hash = jage::core::xxh64(&t, sizeof t, hash); }
        }
        p::release(w);
        wa::buoyancy_short_path(true);
        span = high - low;
        return hash;
    };
    double riding = 0, again = 0, still = 0, far = 0, ignored = 0;
    const std::uint64_t one = run(1, true, true, -22, riding), four = run(4, true, true, -22, again), every = run(4, true, false, -22, ignored);
    (void)run(4, false, true, -22, still);
    const std::uint64_t out = run(4, true, true, -110, far), bare = run(4, false, true, -110, ignored);
    std::printf("    22 m off the beach a crate moves over %.3f m with the surf, %.3f m without; hash %016llx\n", riding, still, static_cast<unsigned long long>(one));
    JAGE_CHECK(one == four && one == every && riding > 0.4 && riding > 3 * still);
    std::printf("    110 m out: %.3f m, hashes %016llx and %016llx\n", far, static_cast<unsigned long long>(out), static_cast<unsigned long long>(bare));
    JAGE_CHECK(out == bare);
}

// The shore follows the ground: on a beach of a tilted box a wall set across it stops the sheet behind it, taking it away brings it
// back; a dry volume over a stretch of the shore keeps the sheet off it, a volume that moves far out at sea makes no tile again
JAGE_TEST(shore, the_shore_follows_the_ground_and_the_dry_volumes) {
    e::World w;
    p::link_physics_components();
    wa::link_water_components();
    const float half = 0.5f * std::atan(0.1f);
    (void)slab(w, {0.5f * std::sin(2 * half), -0.5f * std::cos(2 * half), 0}, {120, 1, 300}, {0, 0, std::sin(half), std::cos(half)});
    p::sync(w);
    (void)calm(w, 0);
    const Vec3 up{5, 0, 4};
    const auto lift = [&](Vec3 at) {
        double most = 0;
        for (int k = 0; k < 24; ++k) {
            wa::set_surface_time(w, 60 + 0.25 * k);
            most = std::max(most, std::fabs(height(w, 60 + 0.25 * k, at)));
        }
        return most;
    };
    const double open = lift(up);
    const e::Entity wall = slab(w, {2.5f, 0, 0}, {1, 8, 300});
    p::sync(w);
    const double walled = lift(up);
    w.destroy(wall);
    p::sync(w);
    const double again = lift(up);
    const e::Entity ship = w.create<Transform, wa::WaterExcluder>();
    w.get<Transform>(ship)->position = {-70, 0, 0};
    w.get<wa::WaterExcluder>(ship)->size = {8, 6, 20};
    (void)lift(up);
    const wa::SurfBuilds before = wa::surf_builds();
    for (int k = 0; k < 5; ++k) { w.get<Transform>(ship)->position.z += 1; w.advance_tick(); (void)lift(up); }
    const wa::SurfBuilds after = wa::surf_builds();
    w.get<Transform>(ship)->position = {0, 0, 4};
    w.get<wa::WaterExcluder>(ship)->size = {8, 6, 60};
    w.advance_tick();
    const double dry = lift(up);
    std::printf("    5 m up the beach the sheet lifts the sea by %.3f m, %.3f m behind a wall, %.3f m without it again, %.3f m behind a dry stretch; a ship out at sea: %llu tiles made again\n", open, walled, again, dry,
                static_cast<unsigned long long>(after.ground + after.field - before.ground - before.field));
    JAGE_CHECK(open > 0.4 && walled < 0.1 && again == open && dry < 0.1);
    JAGE_CHECK(after.ground == before.ground && after.field == before.field);
}

// A lake whose band and wavelength changed reads what a world made with them reads: a late joiner agrees with a server that ran before
JAGE_TEST(shore, a_changed_band_and_wavelength_leave_no_old_field) {
    const auto set = [](e::World& w, e::Entity l, float wavelength, float band) { w.get<wa::Water>(l)->surf_wavelength = wavelength; w.get<wa::Water>(l)->surf_band = band; };
    e::World ran, fresh;
    (void)beach(ran);
    (void)beach(fresh);
    const e::Entity l = lake(ran, 1);
    set(fresh, lake(fresh, 1), 40, 16);
    double apart = 0, lift = 0;
    for (float x = -150; x < 9; x += 3) (void)height(ran, 100, {x, 0, 3});
    set(ran, l, 40, 16);
    for (float x = -150; x < 9; x += 3)
        for (const double t : {100.0, 103.0, 106.0}) {
            const double want = height(fresh, t, {x, 0, 3});
            apart = std::max(apart, std::fabs(height(ran, t, {x, 0, 3}) - want));
            if (x < -70) lift = std::max(lift, std::fabs(want));
        }
    std::printf("    after the change the running world is within %.4f m of a fresh one, whose wave lifts %.3f m over 70 m out\n", apart, lift);
    JAGE_CHECK(apart == 0 && lift > 0.05);
}

// The same ground point read from two scene origins 1 km apart gives one surface, a sea's and a lake's, waves in sets and channels
JAGE_TEST(shore, a_moved_origin_keeps_the_surf_where_it_was) {
    namespace geo = jage::core::geo;
    const jage::core::Vec3d authored = geo::to_ecef({54.5, 10.5, 0});
    const geo::GeodesicDirect east = geo::geodesic_direct(54.5, 10.5, 60, 1000);
    const jage::core::Vec3d moved = geo::to_ecef({east.lat2, east.lon2, 0});
    for (const bool ocean : {false, true}) {
        e::World here, there;
        const auto fill = [&](e::World& w, const jage::core::Vec3d& ecef) {
            const e::Entity o = w.create<jage::scene::SceneOrigin>();
            w.get<jage::scene::SceneOrigin>(o)->frame_ecef = {authored.x, authored.y, authored.z};
            w.get<jage::scene::SceneOrigin>(o)->ecef = {ecef.x, ecef.y, ecef.z};
            const e::Entity ground = beach(w);
            return std::pair{ground, ocean ? calm(w, 1) : lake(w, 1)};
        };
        const auto [ground, body] = fill(here, authored);
        const auto [ground2, body2] = fill(there, moved);
        (void)ground;
        (void)body;
        // the beach as the moved origin sees it: the authored point less the origins' step, turned
        const wa::OceanBinding map = wa::ocean_at(there, 600, 60, false);
        const auto seen = [&](Vec3 p) {
            const double x = static_cast<double>(p.x) - map.phase_offset.x, z = static_cast<double>(p.z) - map.phase_offset.z;
            const auto& m = map.phase_rotation.m;
            return Vec3{static_cast<float>(m[0] * x + m[6] * z), p.y, static_cast<float>(m[2] * x + m[8] * z)};
        };
        const double yaw = std::atan2(map.phase_rotation.m[6], map.phase_rotation.m[0]);
        const jage::schema::Quat turn{0, static_cast<float>(std::sin(0.5 * yaw)), 0, static_cast<float>(std::cos(0.5 * yaw))};
        for (const e::Entity m : {ground2, body2}) {
            if (ocean && m == body2) continue;
            there.get<Transform>(m)->position = seen(there.get<Transform>(m)->position);
            there.get<Transform>(m)->rotation = turn;
        }
        p::sync(there);
        double worst = 0, sum = 0, highest = 0;
        int count = 0;
        for (const double t : {100.0, 101.7, 103.4, 105.1})
            for (float x = -30; x < 9; x += 1.3f)
                for (const float z : {-41.0f, 3.0f, 37.0f}) {
                    const double a = height(here, t, {x, 0, z}), b = height(there, t, seen({x, 0, z}));
                    worst = std::max(worst, std::fabs(a - b));
                    highest = std::max(highest, a);
                    sum += (a - b) * (a - b);
                    ++count;
                }
        const double rms = std::sqrt(sum / count);
        std::printf("    %s: one ground point from two origins 1 km apart, %d points: rms %.4f m, worst %.4f m, crests to %.2f m\n", ocean ? "sea" : "lake", count, rms, worst, highest);
        JAGE_CHECK(rms < 0.01 && worst < 0.1 && highest > 0.4);
    }
}

// Bug: a water clock without end left the wave's cycle no number, which was cast to an integer unchecked
JAGE_TEST(shore, a_time_without_end_samples_nan) {
    e::World w;
    (void)beach(w);
    const e::Entity l = lake(w, 1);
    const wa::SurfShape shape = wa::surf_shape(*w.get_read<wa::Water>(l));
    const std::vector<double> x{-5.0}, z{3.0};
    const wa::SurfTiles t = wa::surf_tiles(w, l, shape, 0, nullptr, x, z);
    const auto lift = [&](double seconds) { return wa::surf_lift(t.of[0].get(), shape, seconds, x[0], z[0], false); };
    JAGE_CHECK(t.of[0] != nullptr && std::isfinite(lift(100).height) && lift(100).height != 0 && std::isfinite(lift(1e15).height));
    JAGE_CHECK(std::isnan(lift(std::numeric_limits<double>::infinity()).height));
}

namespace {
std::shared_ptr<const wa::ExposureTexels> texels(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> values) {
    return std::make_shared<const wa::ExposureTexels>(wa::ExposureTexels{width, height, std::move(values)});
}
template <class T> void name(T& body, std::uint64_t asset, float half) {
    body.surf_exposure.id = asset;
    body.surf_exposure_min = {-half, -half};
    body.surf_exposure_max = {half, half};
}
std::vector<double> heights(e::World& w) {
    std::vector<double> out;
    for (const double t : {100.0, 101.7, 103.4})
        for (float x = -30; x < 9; x += 1.3f)
            for (const float z : {-41.0f, 3.0f, 37.0f}) out.push_back(height(w, t, {x, 0, z}));
    return out;
}
// fsShoreExposure of water_shore.slang over the texels a window keeps
float drawn(const wa::ExposureWindow& w, std::uint32_t i, std::uint32_t k) {
    const auto texel = [&](float col, float row) { return static_cast<float>(w.values[static_cast<std::size_t>(row) * w.stride + static_cast<std::size_t>(col)]) / 255.0f; };
    const float at[2] = {w.at[0] + static_cast<float>(i) * w.at[2], w.at[1] + static_cast<float>(k) * w.at[3]};
    float inside = 1e9f, c[2], far[2], f[2];
    for (int n = 0; n < 2; ++n) {
        inside = std::min(inside, std::min(at[n] - w.map[n], w.map[n] + w.map[n + 2] - at[n]));
        const float q = std::clamp(at[n] - 0.5f, w.map[n], w.map[n] + w.map[n + 2] - 1), last = static_cast<float>(n == 0 ? w.across : w.down) - 1;
        c[n] = std::floor(q);
        f[n] = q - c[n];
        far[n] = std::clamp(std::min(c[n] + 1, w.map[n] + w.map[n + 2] - 1), 0.0f, last);
        c[n] = std::clamp(c[n], 0.0f, last);
    }
    if (inside <= 0) return 1;
    const float a = std::lerp(texel(c[0], c[1]), texel(far[0], c[1]), f[0]), b = std::lerp(texel(c[0], far[1]), texel(far[0], far[1]), f[0]), held = std::lerp(a, b, f[1]);
    return inside >= 4 ? held : std::lerp(1.0f, held, inside / 4);
}
}  // namespace

// The surf exposure map between its texels, at its edge and beyond: 1 outside, no step on the way in, and the texels a drawn window keeps give the same
JAGE_TEST(shore, an_exposure_map_runs_to_one_at_its_edge_without_a_step) {
    std::vector<std::uint8_t> values(256, 0);
    values[7 * 16 + 9] = 255;
    const wa::SurfExposure map{-64, -64, 64, 64, texels(16, 16, values)};
    JAGE_CHECK(wa::surf_exposure_at(map, 0, 0) == 0 && wa::surf_exposure_at(map, 12, -4) == 1 && wa::surf_exposure_at(map, 16, -4) == 0.5);
    JAGE_CHECK(wa::surf_exposure_at(map, -64, 0) == 1 && wa::surf_exposure_at(map, 64.5, 0) == 1 && wa::surf_exposure_at(map, 0, -1000) == 1 && wa::surf_exposure_at(map, -48, 0) == 0.5);
    double last = 1, steepest = 0;
    for (double x = -70; x <= 70; x += 0.25) {
        const double v = wa::surf_exposure_at(map, x, 40.3);
        steepest = std::max(steepest, std::fabs(v - last));
        last = v;
    }
    std::printf("    across the map in steps of 0.25 m the value moves by %.4f at most\n", steepest);
    JAGE_CHECK(steepest < 0.01 && last == 1);
    // a wide map with every value, seen through windows inside it, over its edge and beside it, at both cell sizes
    std::vector<std::uint8_t> many(97 * 61);
    for (std::size_t n = 0; n < many.size(); ++n) many[n] = static_cast<std::uint8_t>(n * 37 % 256);
    const wa::SurfExposure wide{-1000, 300, -224, 910, texels(97, 61, many)};
    double worst = 0;
    std::size_t kept = 0;
    for (const auto& [x, z, cell, size] : {std::array<double, 4>{-700, 500, 0.5, 512}, std::array<double, 4>{-1100, 250, 0.5, 512}, std::array<double, 4>{-300, 860, 1, 256}}) {
        const wa::ExposureWindow w = wa::exposure_window(wide, x, z, cell, static_cast<std::uint32_t>(size));
        JAGE_CHECK(!w.values.empty() && w.values.size() == std::size_t{w.stride} * w.down && w.stride % 4 == 0);
        if (w.values.empty()) return;
        kept = std::max(kept, w.values.size());
        for (std::uint32_t k = 0; k < static_cast<std::uint32_t>(size); k += 7)
            for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(size); i += 5)
                worst = std::max(worst, std::fabs(static_cast<double>(drawn(w, i, k)) - wa::surf_exposure_at(wide, x + (i + 0.5) * cell, z + (k + 0.5) * cell)));
    }
    std::printf("    a window keeps %zu bytes at most and lies within %.6f of the map\n", kept, worst);
    JAGE_CHECK(worst < 1e-4 && kept < 2000);
    JAGE_CHECK(wa::exposure_window(wide, -200, 300, 0.5, 512).values.empty() && wa::exposure_window({-64, -64, 64, 64, texels(2, 2, {255, 255, 255, 255})}, -64, -64, 0.5, 256).values.empty());
    // texels that fit no texture and a rectangle without area leave the surf whole
    JAGE_CHECK(!wa::bind_surf_exposure(77, {wa::kExposureSide + 1, 1, std::vector<std::uint8_t>(wa::kExposureSide + 1)}) && !wa::bind_surf_exposure(77, {4, 4, std::vector<std::uint8_t>(15)}));
    e::World w;
    (void)beach(w);
    const e::Entity l = lake(w, 1);
    JAGE_CHECK(wa::bind_surf_exposure(78, {4, 4, std::vector<std::uint8_t>(16, 0)}));
    JAGE_CHECK(wa::surf_exposure(w, l, {78, {-8, -8}, {8, 8}}) != nullptr && wa::surf_exposure(w, l, {78, {0, 0}, {0, 0}}) == nullptr && wa::surf_exposure(w, l, {78, {-8, 8}, {8, -8}}) == nullptr);
    wa::release_surf(w);
}

// A lee carries no surf and the open water all of it; a map of ones and no map are the same bits, and two worlds with one map agree
JAGE_TEST(shore, the_sampler_scales_the_surf_by_the_exposure_map) {
    for (const std::uint8_t value : {std::uint8_t{0}, std::uint8_t{128}, std::uint8_t{255}}) JAGE_CHECK(wa::bind_surf_exposure(1000u + value, {64, 64, std::vector<std::uint8_t>(4096, value)}));
    for (const bool ocean : {false, true}) {
        e::World w, twin;
        (void)beach(w);
        (void)beach(twin);
        const e::Entity body = ocean ? calm(w, 1) : lake(w, 1), body2 = ocean ? calm(twin, 1) : lake(twin, 1);
        const auto with = [&](e::World& world, e::Entity b, std::uint64_t asset) {
            if (ocean) name(*world.get<wa::Ocean>(b), asset, 400);
            else name(*world.get<wa::Water>(b), asset, 400);
            return heights(world);
        };
        const std::vector<double> open = heights(w);
        const wa::SurfBuilds made = wa::surf_builds();
        const std::vector<double> ones = with(w, body, 1255), half = with(w, body, 1128);
        const wa::SurfBuilds after = wa::surf_builds();
        const std::vector<double> half2 = with(twin, body2, 1128), flat = with(w, body, 1000), again = with(w, body, 0);
        // no exposure is the water of a body without surf
        e::World bare;
        (void)beach(bare);
        const e::Entity body3 = ocean ? calm(bare, 1) : lake(bare, 1);
        if (ocean) bare.get<wa::Ocean>(body3)->surf_height = 0;
        else bare.get<wa::Water>(body3)->surf_height = 0;
        JAGE_CHECK(flat == heights(bare));
        double lift = 0, lee = 0;
        for (std::size_t i = 0; i < open.size(); ++i) {
            lift += std::fabs(open[i] - flat[i]);
            lee += std::fabs(half[i] - flat[i]);
        }
        std::printf("    %s: %zu points, the surf lifts by %.3f m on average in the open, %.3f m at half exposure; the ground tiles made for the maps: %llu\n", ocean ? "sea" : "lake", open.size(),
                    lift / static_cast<double>(open.size()), lee / static_cast<double>(open.size()), static_cast<unsigned long long>(after.ground - made.ground));
        JAGE_CHECK(open == ones && open == again && half == half2 && lift > 0.05 * static_cast<double>(open.size()) && lee > 0.2 * lift && lee < 0.8 * lift);
        JAGE_CHECK(after.ground == made.ground && after.field > made.field);
        wa::release_surf(w);
        wa::release_surf(twin);
        wa::release_surf(bare);
    }
}

// The map as a project's texture: a scene brings it with its reads, a body made later asks for it and keeps its whole surf until it is there,
// and a changed file replaces the old map without a moment of neither; no graphics device anywhere
JAGE_TEST(shore, an_exposure_texture_is_read_with_the_scene_and_beside_the_frames) {
    namespace pf = jage::platform;
    namespace as = jage::assets;
    namespace sc = jage::scene;
    const jage::test::TempDir temp("surf-exposure");
    const std::string folder = pf::join(temp.path(), "project"), file = pf::join(folder, "assets/lee.png");
    const auto paint = [&](std::uint8_t red) {
        as::Image image;
        image.width = image.height = 8;
        image.pixels.assign(8 * 8 * 4, 255);
        for (std::size_t i = 0; i < 64; ++i) image.pixels[i * 4] = red;
        return pf::write_file(file, as::encode_png(image));
    };
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "Lee", error) && paint(0));
    std::uint64_t id = 0;
    {
        as::Database db(folder);
        JAGE_CHECK(db.open());
        db.scan();
        if (const auto record = db.find_path("lee.png"); record != nullptr) id = record->id.value;
        JAGE_CHECK(id != 0 && db.save_manifest());
    }
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    if (id == 0) return;
    e::World open;
    (void)beach(open);
    (void)lake(open, 1);
    const std::vector<double> whole = heights(open);
    // the scene's own way: the reads the scene waits for, then the binding
    sc::Document doc;
    jage::core::json::Object water;
    water.emplace_back("surf_exposure", jage::core::json::Value(as::AssetId{id}.str()));
    doc.create("lake", sc::LocalId{}).components["Water"] = jage::core::json::Value(std::move(water));
    e::World w;
    (void)beach(w);
    const e::Entity l = lake(w, 1);
    name(*w.get<wa::Water>(l), id, 400);
    const std::uint64_t before = wa::water_asset_revision();
    sc::SceneReads reads;
    const sc::SceneBinding bind = sc::prepare_scene_files(project, doc, false, &reads);
    JAGE_CHECK(bind && !reads.empty());
    for (const auto& done : reads) done->wait(false);
    if (!bind) return;
    const std::array<e::Entity, 1> rows{l};
    bind(w, rows);
    const std::vector<double> lee = heights(w);
    // a body the scene does not know, in a world whose project the binding told
    const e::Entity late = calm(w, 1);
    w.get<Transform>(late)->position = {0, -20, 0};
    const auto until = [&](auto&& there) {
        for (int k = 0; k < 2000 && !there(); ++k) pf::sleep_ns(5'000'000);
        return there();
    };
    const wa::ExposureRef ref{id, {-400, -400}, {400, 400}};
    JAGE_CHECK(until([&] { return wa::surf_exposure(w, late, ref) != nullptr; }) && wa::water_asset_revision() > before);
    // another picture: the old map holds until the new one is there
    const std::shared_ptr<const wa::SurfExposure> old = wa::surf_exposure(w, l, ref);
    JAGE_CHECK(paint(255));
    wa::forget_surf_exposure(id);
    std::size_t neither = 0;
    std::shared_ptr<const wa::SurfExposure> now;
    JAGE_CHECK(until([&] { now = wa::surf_exposure(w, l, ref); neither += now == nullptr ? 1u : 0u; return now != old && now != nullptr; }));
    JAGE_CHECK(neither == 0 && old && old->texels->values.front() == 0 && now && now->texels->values.front() == 255 && heights(w) == whole);
    // a texture the project lacks: the map before it goes, the surf is whole
    JAGE_CHECK(paint(0));
    wa::forget_surf_exposure(id);
    JAGE_CHECK(until([&] { now = wa::surf_exposure(w, l, ref); return now != nullptr && now->texels->values.front() == 0; }) && heights(w) == lee);
    name(*w.get<wa::Water>(l), 0x1234, 400);
    JAGE_CHECK(until([&] { return wa::surf_exposure(w, l, {0x1234, ref.min, ref.max}) == nullptr; }) && heights(w) == whole);
    double left = 0;
    for (std::size_t i = 0; i < whole.size(); ++i) left = std::max(left, std::fabs(whole[i] - lee[i]));
    std::printf("    the scene's map takes up to %.3f m of surf away; %zu looks without a map while the file changed\n", left, neither);
    JAGE_CHECK(left > 0.3);
    for (e::World* world : {&open, &w}) wa::release_surf(*world);
}

// What the shore costs: the first sample's tiles, then a sample on kept tiles
JAGE_TEST(shore, a_sample_on_kept_tiles_is_cheap) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(4);
    e::World w;
    (void)beach(w);
    const e::Entity l = lake(w, 1);
    const wa::SurfShape shape = wa::surf_shape(*w.get_read<wa::Water>(l));
    std::vector<double> x, z;
    for (int i = 0; i < 4096; ++i) { x.push_back(-60 + 0.017 * i); z.push_back(0.021 * i - 40); }
    const auto ms = [](std::chrono::steady_clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const wa::SurfBuilds b0 = wa::surf_builds();
    const auto t0 = std::chrono::steady_clock::now();
    const wa::SurfTiles cold = wa::surf_tiles(w, l, shape, 0, nullptr, x, z);
    const auto t1 = std::chrono::steady_clock::now();
    const wa::SurfBuilds b1 = wa::surf_builds();
    const wa::SurfTiles warm = wa::surf_tiles(w, l, shape, 0, nullptr, x, z);
    const auto t2 = std::chrono::steady_clock::now();
    double sum = 0;
    for (std::size_t i = 0; i < x.size(); ++i) sum += wa::surf_lift(warm.of[i].get(), shape, 100, x[i], z[i], false).height;
    const auto t3 = std::chrono::steady_clock::now();
    const wa::SurfBuilds b2 = wa::surf_builds();
    std::printf("    %llu ground and %llu field tiles in %.2f ms; 4096 points: %.3f ms to find their tiles, %.3f ms to lift (mean %.3f m)\n", static_cast<unsigned long long>(b1.ground - b0.ground),
                static_cast<unsigned long long>(b1.field - b0.field), ms(t1 - t0), ms(t2 - t1), ms(t3 - t2), sum / 4096);
    JAGE_CHECK(b2.ground == b1.ground && b2.field == b1.field && b1.field > b0.field && cold.of == warm.of);
}
