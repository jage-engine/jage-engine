// Gust fronts (manual 38): they travel with the wind, differ across it, are the same everywhere, and leave a steady or calm wind its bits.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"
#include "jage/weather/gust_bounds.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"

namespace w = jage::weather;

namespace {
w::ResolvedWeather blowing(float speed, float direction, float gustiness) {
    w::Weather we;
    we.preset = w::WeatherPreset::Custom;
    we.wind_speed = speed; we.wind_direction = direction; we.gustiness = gustiness;
    return w::resolve(we, 0, 60);
}
// the lag in frames at which `b` follows `a` best, and how well
struct Lag { int frames = 0; double match = 0; };
Lag lag_of(const std::vector<double>& a, const std::vector<double>& b, int most) {
    Lag best;
    best.match = -2;
    for (int lag = -most; lag <= most; ++lag) {
        double ma = 0, mb = 0, n = 0;
        for (int i = 0; i < static_cast<int>(a.size()); ++i) if (i + lag >= 0 && i + lag < static_cast<int>(b.size())) { ma += a[static_cast<std::size_t>(i)]; mb += b[static_cast<std::size_t>(i + lag)]; ++n; }
        ma /= n; mb /= n;
        double ab = 0, aa = 0, bb = 0;
        for (int i = 0; i < static_cast<int>(a.size()); ++i) {
            if (i + lag < 0 || i + lag >= static_cast<int>(b.size())) continue;
            const double x = a[static_cast<std::size_t>(i)] - ma, y = b[static_cast<std::size_t>(i + lag)] - mb;
            ab += x * y; aa += x * x; bb += y * y;
        }
        const double match = ab / std::sqrt(std::max(aa * bb, 1e-30));
        if (match > best.match) best = {lag, match};
    }
    return best;
}
// a hill 30 m high across the wind at x = 0, and level ground from 150 m on
bool hill_present(jage::ecs::World&) { return true; }
std::uint64_t hill_changes(jage::ecs::World&, std::uint64_t, std::vector<float>& boxes) { boxes.clear(); return 1; }
void hill_heights(jage::ecs::World&, double x, double, float spacing, std::uint32_t side, std::span<float> out) {
    for (std::uint32_t k = 0; k < side; ++k)
        for (std::uint32_t i = 0; i < side; ++i) {
            const double at = x + (static_cast<double>(i) + 0.5) * static_cast<double>(spacing);
            out[std::size_t{k} * side + i] = static_cast<float>(30.0 * std::max(0.0, 1.0 - std::fabs(at) / 60.0));
        }
}
}  // namespace

// Acceptance: two places 20 m apart along the wind have their strongest moment one travel time apart, across the wind they differ; the wind
// at large, which every reader had before, answers both places in the same moment.
JAGE_TEST(gusts, a_front_travels_with_the_wind) {
    const w::ResolvedWeather r = blowing(10, 30, 0.8f);
    const double tx = std::sin(30 * 3.14159265358979 / 180), tz = std::cos(30 * 3.14159265358979 / 180);
    std::vector<double> here, along, across, large_here, large_along;
    for (int i = 0; i < 300 * 30; ++i) {
        const double t = i / 30.0;
        const auto speed = [&](double x, double z) { const w::Vec3 v = w::wind_at(r, t, {static_cast<float>(x), 0, static_cast<float>(z)}); return std::hypot(static_cast<double>(v.x), static_cast<double>(v.z)); };
        here.push_back(speed(0, 0));
        along.push_back(speed(20 * tx, 20 * tz));
        across.push_back(speed(40 * tz, -40 * tx));
        const w::Vec3 v = w::wind_at(r, t);
        large_here.push_back(std::hypot(static_cast<double>(v.x), static_cast<double>(v.z)));
        large_along.push_back(large_here.back());
    }
    const Lag a = lag_of(here, along, 90), c = lag_of(here, across, 90), old = lag_of(large_here, large_along, 90);
    std::printf("20 m along the wind of 10 m/s: %.3f s later (match %.3f); 40 m across it: match %.3f; the wind at large: %.3f s\n", a.frames / 30.0, a.match, c.match, old.frames / 30.0);
    JAGE_CHECK(std::fabs(a.frames / 30.0 - 2.0) < 0.05 && a.match > 0.6);
    JAGE_CHECK(c.match < 0.35);
    JAGE_CHECK(old.frames == 0);
}

// Acceptance: gustiness 0 and calm keep every bit of the wind at large, at every place
JAGE_TEST(gusts, a_steady_or_calm_wind_keeps_its_bits_everywhere) {
    bool same = true;
    for (const float gustiness : {0.0f, 0.7f})
        for (const float speed : {0.0f, 7.0f}) {
            if (gustiness > 0 && speed > 0) continue;
            const w::ResolvedWeather r = blowing(speed, 77, gustiness);
            for (int i = 0; i < 400; ++i) {
                const double t = i * 0.37;
                const w::Vec3 a = w::wind_at(r, t), b = w::wind_at(r, t, {static_cast<float>(i) * 13.1f, 2, static_cast<float>(i) * -7.7f}, 0.5f);
                same &= a.x == b.x && a.y == b.y && a.z == b.z && !w::gust_field(r, t).active;
            }
        }
    JAGE_CHECK(same);
}

// Acceptance: a server and its clients have the same wind at the same place and tick, in any order of asking; the bits are pinned
JAGE_TEST(gusts, two_worlds_have_the_same_wind) {
    jage::ecs::World server, client;
    jage::scene::link_builtin_components();
    w::link_weather_components();
    for (jage::ecs::World* world : {&server, &client}) {
        w::Weather& we = *world->get<w::Weather>(world->create<w::Weather>());
        we.preset = w::WeatherPreset::Clear; we.target = w::WeatherPreset::Storm; we.transition_seconds = 30; we.transition_start = 100; we.seed = 9;
        const jage::ecs::Entity zone = world->create<jage::scene::Transform, w::WeatherZone>();
        w::WeatherZone& z = *world->get<w::WeatherZone>(zone);
        z.preset = w::WeatherPreset::Custom; z.wind_speed = 18; z.wind_direction = 120; z.gustiness = 0.9f; z.size = {200, 200, 200};
    }
    constexpr int kSamples = 512;
    const auto ask = [](jage::ecs::World& world, int i) { return w::wind_sample(world, static_cast<std::uint64_t>(i) * 7, 60, {static_cast<float>(i % 23) * 11.0f - 120.0f, 1.5f, static_cast<float>(i % 17) * 13.0f - 100.0f}); };
    std::vector<w::WindSample> a(kSamples), b(kSamples);
    for (int i = 0; i < kSamples; ++i) a[static_cast<std::size_t>(i)] = ask(server, i);
    for (int i = kSamples - 1; i >= 0; --i) b[static_cast<std::size_t>(i)] = ask(client, i);
    bool same = true;
    std::uint64_t h = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const float x[5] = {a[i].velocity.x, a[i].velocity.z, a[i].speed, a[i].gust, a[i].share}, y[5] = {b[i].velocity.x, b[i].velocity.z, b[i].speed, b[i].gust, b[i].share};
        same &= std::equal(std::begin(x), std::end(x), std::begin(y));
        h = jage::core::xxh64(x, sizeof x, h);
    }
    std::printf("wind hash %016llx\n", static_cast<unsigned long long>(h));
    JAGE_CHECK(same);
    JAGE_CHECK(h == 0x99b90b5bee0c02b4ull);
}

// A wind that rises or turns carries the fronts on from where they are, however long the game has run
JAGE_TEST(gusts, a_changing_wind_carries_the_fronts_no_faster_than_it_blows) {
    constexpr std::uint32_t kHz = 60;
    constexpr std::uint64_t kHour = 3600 * kHz;
    w::Weather we;
    we.preset = we.target = w::WeatherPreset::Custom;
    we.wind_speed = 4; we.gustiness = 0.7f; we.wind_direction = 30;
    w::WeatherWay way = w::way_step(we, {}, 0, kHz);
    w::GustField last, aged;
    double fastest = 0, by_age = 0, blown = 0, length = 0;
    for (std::uint64_t k = 0; k < 90 * kHz; ++k) {
        const std::uint64_t step = kHour + k;
        // a storm rises over a minute, then the wind turns at once
        if (k == 0) { we.target = w::WeatherPreset::Storm; we.transition_seconds = 60; we.transition_start = step; }
        if (k == 75 * kHz) { we.transition_seconds = 0; we.wind_speed = 12; we.wind_direction = 140; }
        way = w::way_step(we, way, step, kHz);
        const double seconds = static_cast<double>(step) / kHz;
        const w::ResolvedWeather now = w::resolve(we, step, kHz);
        const w::WindWay carried = w::wind_way(we, &way, seconds, kHz);
        const w::GustField f = w::gust_field(now, seconds, {}, carried);
        blown = std::max(blown, static_cast<double>(now.wind_speed));
        const auto quickest = [&](const w::GustField& a, const w::GustField& b) {
            double most = 0;
            for (const w::GustLayer& l : a.layers)
                for (const w::GustLayer& p : b.layers)
                    if (b.active && p.seed == l.seed) most = std::max(most, std::hypot(l.carried_x - p.carried_x, l.carried_z - p.carried_z) * kHz);
            return most;
        };
        // the same by the age of a layer, as a wind that is not the world's goes: up to the minute's end, before the wind turns
        const w::GustField old = w::gust_field(now, seconds);
        if (k < 75 * kHz) by_age = std::max(by_age, quickest(old, aged));
        aged = old;
        fastest = std::max(fastest, quickest(f, last));
        if (k > 0) fastest = std::max(fastest, (carried.length - length) * kHz);
        length = carried.length;
        last = f;
    }
    std::printf("an hour in, 4 m/s to a storm and a turn: the fronts at most %.3f m/s, by their age %.3f, the wind at most %.3f\n", fastest, by_age, blown);
    JAGE_CHECK(blown > 20 && fastest <= blown + 1e-3 && by_age > blown + 1);
}

// The share keeps a mean of 0.5 at every speed, so a weather's mean wind stays what it says, and fronts are found in it
JAGE_TEST(gusts, the_share_has_a_mean_of_one_half) {
    bool ok = true;
    for (const float speed : {3.0f, 9.0f, 24.0f}) {
        const w::ResolvedWeather r = blowing(speed, 200, 1);
        double sum = 0, highest = 0;
        int n = 0, strong = 0;
        for (int t = 0; t < 60; ++t) {
            const w::GustField f = w::gust_field(r, t * 7.3);
            for (int i = 0; i < 400; ++i, ++n) {
                const double g = static_cast<double>(w::gust_share(f, (i % 20) * 17.0 - 170.0, static_cast<double>(i / 20) * 19.0 + 900.0));
                sum += g; highest = std::max(highest, g); strong += g > 0.75 ? 1 : 0;
            }
        }
        std::printf("%.0f m/s: mean share %.4f, highest %.3f, above 0.75 in %.1f %% of the ground\n", static_cast<double>(speed), sum / n, highest, 100.0 * strong / n);
        ok &= std::fabs(sum / n - 0.5) < 0.02 && highest > 0.9 && highest <= 1.0 && strong > n / 100;
    }
    JAGE_CHECK(ok);
}

// Far from the origin and late in the day a wind that freshens and turns moves the fronts by its own way alone: no place jumps
JAGE_TEST(gusts, a_changing_wind_moves_no_front_away) {
    const float x = 48'000, z = -31'000;
    float steady = 0, changing = 0, last[2] = {};
    for (int i = 0; i <= 60 * 20; ++i) {
        const double t = 90'000.0 + i / 60.0;
        const float g[2] = {w::gust_share(w::gust_field(blowing(14, 40, 0.7f), t), static_cast<double>(x), static_cast<double>(z)),
                            w::gust_share(w::gust_field(blowing(5.0f + static_cast<float>(i) * 0.015f, 40.0f + static_cast<float>(i) * 0.05f, 0.7f), t), static_cast<double>(x), static_cast<double>(z))};
        if (i > 0) { steady = std::max(steady, std::fabs(g[0] - last[0])); changing = std::max(changing, std::fabs(g[1] - last[1])); }
        last[0] = g[0]; last[1] = g[1];
    }
    std::printf("largest step of the share between two frames: %.4f in a steady wind, %.4f while it freshens from 5 to 23 m/s and turns by 60 degrees\n", static_cast<double>(steady), static_cast<double>(changing));
    JAGE_CHECK(changing < 0.25f);
}

// A thing with a period of its own answers a front late, goes past its height and swings out behind it
JAGE_TEST(gusts, a_swinging_thing_answers_late_and_swings_out) {
    const w::ResolvedWeather r = blowing(12, 0, 1);
    std::vector<double> wind, tree;
    double over = 0, under = 1, wind_low = 1, wind_high = 0;
    for (int i = 0; i < 400 * 30; ++i) {
        const w::GustField f = w::gust_field(r, i / 30.0);
        wind.push_back(static_cast<double>(w::gust_share(f, 5, 5)));
        tree.push_back(static_cast<double>(w::gust_answer(f, 5, 5, {1.6f, 0.15f})));
        over = std::max(over, tree.back()); under = std::min(under, tree.back());
        wind_high = std::max(wind_high, wind.back()); wind_low = std::min(wind_low, wind.back());
    }
    const Lag late = lag_of(wind, tree, 60);
    std::printf("a period of 1.6 s: %.3f s late (match %.3f), %.3f to %.3f where the wind is %.3f to %.3f\n", late.frames / 30.0, late.match, under, over, wind_low, wind_high);
    JAGE_CHECK(late.frames > 3 && late.frames < 30);
    JAGE_CHECK(over > wind_high && under < 0.458 - 0.02 && wind_low < 0.458);  // both fall under the lull behind a front
}

// Acceptance: a hill gives lee behind it and a ridge takes more; level ground and a world without ground stay as they are
// the bound a box or a kept shadow of a swaying thing takes holds everywhere, and is no more than what the field nearly reaches
JAGE_TEST(gusts, no_place_passes_the_fields_bounds) {
    float speeds = 0, rates = 0;
    for (const float speed : {5.0f, 12.0f, 20.0f})
        for (const float period : {0.3f, 1.2f, 4.6f}) {
            const w::ResolvedWeather r = blowing(speed, 70, 0.75f);
            const w::GustReader reader{period, 0.15f};
            const w::GustBounds most = w::gust_bounds(w::gust_field(r, 0), reader, 1.35f);
            const auto over = [&](float share) { return 1.0f + r.gustiness * (2.0f * share - 1.0f); };
            float fastest = 0, steepest = 0;
            for (int k = 0; k < 40; ++k) {
                const w::GustField now = w::gust_field(r, 7.3 * k), next = w::gust_field(r, 7.3 * k + 1.0 / 60.0);
                for (int i = 0; i < 3000; ++i) {
                    const double x = 1.7 * (i % 60), z = 2.1 * (i / 60);
                    const float a = over(w::gust_answer(now, x, z, reader, 1.35f)), b = over(w::gust_answer(next, x, z, reader, 1.35f));
                    fastest = std::max(fastest, a);
                    steepest = std::max(steepest, std::fabs(b - a) * 60.0f);
                }
            }
            std::printf("    %.0f m/s, period %.1f s: %.2f of at most %.2f, %.2f a second of at most %.2f\n", static_cast<double>(speed), static_cast<double>(period), static_cast<double>(fastest), static_cast<double>(most.speed),
                        static_cast<double>(steepest), static_cast<double>(most.rate));
            JAGE_CHECK(fastest <= most.speed && steepest <= most.rate);
            speeds = std::max(speeds, fastest / most.speed);
            rates = std::max(rates, steepest / most.rate);
        }
    JAGE_CHECK(speeds > 0.7f && rates > 0.4f);
    const w::GustBounds calm = w::gust_bounds(w::gust_field(blowing(12, 70, 0), 5), {1.0f, 0.15f});
    JAGE_CHECK(calm.speed == 1.0f && calm.rate == 0.0f);
}

JAGE_TEST(gusts, hills_shelter_and_ridges_take_more) {
    jage::ecs::World world;
    const auto open = [&](double x) { return w::ground_exposure(world, x, 6, 1, 0); };
    w::set_ground_source({});
    const float none = open(40);
    w::set_ground_source({&hill_present, &hill_changes, &hill_heights});
    const float windward = open(-400), ridge = open(0), lee = open(48), behind = open(400);
    std::array<float, 16> grid{};
    w::ground_exposures(world, 3, 0, 4, 1, 0, grid);
    std::printf("exposure: windward %.3f, ridge %.3f, lee %.3f, far behind %.3f, without ground %.3f\n", static_cast<double>(windward), static_cast<double>(ridge), static_cast<double>(lee), static_cast<double>(behind), static_cast<double>(none));
    w::set_ground_source({});
    JAGE_CHECK(none == 1 && windward == 1 && behind == 1);
    JAGE_CHECK(ridge > 1.2f && ridge <= w::kExposureRidge && lee < 0.6f && lee >= w::kExposureLee);
    JAGE_CHECK(std::fabs(grid[1] - lee) < 1e-6f);  // node 4 lies at 48 m
}

// A Flat world's places are its own whatever origin a machine draws them around: the server at zero, a client near the camera and after a move
JAGE_TEST(gusts, a_flat_worlds_origin_leaves_every_front_and_lee_over_its_ground) {
    jage::scene::link_builtin_components();
    w::link_weather_components();
    static double hill = 0;  // the hill's ridge in the coordinates of the world that asks
    constexpr double kFrom = 700'000.0, kHill = kFrom + 101.5;
    w::set_ground_source({&hill_present, &hill_changes, [](jage::ecs::World& world, double x, double z, float spacing, std::uint32_t side, std::span<float> out) { hill_heights(world, x - hill, z, spacing, side, out); }});
    const auto winds = [&](const jage::core::Vec3d& origin) {
        jage::ecs::World world;
        w::Weather& we = *world.get<w::Weather>(world.create<w::Weather>());
        we.preset = w::WeatherPreset::Custom; we.wind_speed = 9; we.wind_direction = 70; we.gustiness = 0.8f;
        const jage::ecs::Entity zone = world.create<jage::scene::WorldPosition, jage::scene::Transform, w::WeatherZone>();
        world.get<jage::scene::WorldPosition>(zone)->ecef = {kFrom + 260.0, 0.0, 120.0};
        world.get<jage::scene::Transform>(zone)->position = {static_cast<float>(kFrom + 260.0 - origin.x), static_cast<float>(-origin.y), static_cast<float>(120.0 - origin.z)};
        w::WeatherZone& wz = *world.get<w::WeatherZone>(zone);
        wz.shape = w::ZoneShape::Sphere; wz.radius = 60; wz.blend = 20; wz.preset = w::WeatherPreset::Storm; wz.wind_direction = 200;
        auto& o = *world.get<jage::scene::SceneOrigin>(world.create<jage::scene::SceneOrigin>());
        o.space = jage::scene::WorldSpace::Flat;
        o.ecef = {origin.x, origin.y, origin.z};
        hill = kHill - origin.x;
        std::vector<w::WindSample> out;
        for (int i = 0; i < 400; ++i) {
            const double x = kFrom + (i % 20) * 16.0, z = (i / 20) * 12.0;
            out.push_back(w::wind_sample(world, 4321, 60, {static_cast<float>(x - origin.x), static_cast<float>(-origin.y), static_cast<float>(z - origin.z)}, {1.6f, 0.15f}));
        }
        return out;
    };
    const std::vector<w::WindSample> server = winds({kFrom, 0, 0});
    bool ok = true;
    for (const jage::core::Vec3d& origin : {jage::core::Vec3d{kFrom + 1000.0, 0, 0}, jage::core::Vec3d{kFrom - 1023.25, 40, 517.5}}) {
        const std::vector<w::WindSample> client = winds(origin);
        float share = 0, exposure = 0, way = 0, low = 1, high = 0;
        for (std::size_t i = 0; i < server.size(); ++i) {
            share = std::max(share, std::fabs(client[i].share - server[i].share));
            exposure = std::max(exposure, std::fabs(client[i].exposure - server[i].exposure));
            way = std::max(way, std::hypot(client[i].velocity.x - server[i].velocity.x, client[i].velocity.z - server[i].velocity.z));
            low = std::min(low, server[i].exposure); high = std::max(high, server[i].exposure);
        }
        std::printf("    an origin %.2f m off: the share differs by at most %.5f, the exposure by %.5f (of %.2f to %.2f), the wind by %.4f m/s\n", origin.x - kFrom, static_cast<double>(share), static_cast<double>(exposure),
                    static_cast<double>(low), static_cast<double>(high), static_cast<double>(way));
        ok &= share < 0.001f && exposure < 0.001f && way < 0.02f && high - low > 0.3f;
    }
    w::set_ground_source({});
    JAGE_CHECK(ok);
}

// The origin of an Earth scene moves by a kilometre: the wind over a place of the ground stays, near where the scene was authored and 100 km out
JAGE_TEST(gusts, a_moved_origin_leaves_every_front_over_its_ground) {
    namespace g = jage::core::geo;
    jage::scene::link_builtin_components();
    w::link_weather_components();
    const g::LocalFrame authored = g::enu_frame(g::Geodetic{0.8936, 0.1239, 200});
    const auto at = [&](double x, double z) { return g::from_local(authored, {x, 0, z}); };
    const auto shares = [&](const jage::core::Vec3d& origin, const std::vector<jage::core::Vec3d>& ground) {
        jage::ecs::World world;
        w::Weather& we = *world.get<w::Weather>(world.create<w::Weather>());
        we.preset = w::WeatherPreset::Custom; we.wind_speed = 9; we.wind_direction = 70; we.gustiness = 0.8f;
        auto& o = *world.get<jage::scene::SceneOrigin>(world.create<jage::scene::SceneOrigin>());
        o.ecef = {origin.x, origin.y, origin.z};
        o.frame_ecef = {authored.origin.x, authored.origin.y, authored.origin.z};
        const g::LocalFrame scene = g::enu_frame_at(origin);
        std::vector<double> out;
        for (const jage::core::Vec3d& p : ground) {
            const jage::core::Vec3d here = g::to_local(scene, p);
            const w::WindSample s = w::wind_sample(world, 4321, 60, {static_cast<float>(here.x), 0, static_cast<float>(here.z)}, {1.6f, 0.15f});
            out.push_back(static_cast<double>(s.share));
        }
        return out;
    };
    bool ok = true;
    for (const double away : {0.0, 100000.0}) {
        const g::LocalFrame level = g::enu_frame_at(at(away, 0));
        std::vector<jage::core::Vec3d> ground;
        for (int i = 0; i < 400; ++i) ground.push_back(g::from_local(level, {300 + (i % 20) * 21.0, 0, 150 + static_cast<double>(i / 20) * 17.0}));
        const std::vector<double> before = shares(at(away, 0), ground), after = shares(at(away + 1000, 0), ground);
        double most = 0, sum = 0, low = 1, high = 0;
        for (std::size_t i = 0; i < before.size(); ++i) {
            const double d = std::fabs(after[i] - before[i]);
            most = std::max(most, d); sum += d; low = std::min(low, before[i]); high = std::max(high, before[i]);
        }
        std::printf("%.0f km out: the share moves by %.5f on average and %.5f at most, of %.3f to %.3f\n", away / 1000, sum / 400, most, low, high);
        ok &= sum / 400 < 0.005 && most < 0.05 && high - low > 0.3;
    }
    JAGE_CHECK(ok);
}
