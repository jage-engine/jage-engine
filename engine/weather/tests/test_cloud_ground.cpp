// The clouds and the land (manual 38, "Clouds and the land"): one test per acceptance line and per fault found, on a valley between two ridges.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/regions.hpp"
#include "jage/weather/weather.hpp"

namespace {
namespace w = jage::weather;
namespace ecs = jage::ecs;
namespace dm = jage::core::detmath;

struct Workers {
    explicit Workers(unsigned n) { jage::jobs::start(n); }
    ~Workers() { jage::jobs::stop(); }
};

// a valley along x, 6 km from crest to crest, its peaks 1800 m high and 2600 m apart
float valley_height(double x, double z) {
    const double side = (std::abs(z) - 3000.0) / 1100.0;
    return static_cast<float>(1800.0 * dm::exp(-side * side) * (0.72 + 0.28 * dm::cos(x * 6.283185307179586 / 2600.0)));
}
w::GroundHeights valley_heights(float scale = 1.0f) {
    w::GroundHeights h;
    h.x = h.z = -6000;
    h.step = 32;
    h.width = h.depth = 376;
    h.key = 7;
    h.row = [scale](std::uint32_t z, std::span<float> out) {
        for (std::size_t x = 0; x < out.size(); ++x) out[x] = scale * valley_height(-6000.0 + 32.0 * static_cast<double>(x), -6000.0 + 32.0 * static_cast<double>(z));
    };
    return h;
}
std::shared_ptr<const w::CloudGround> valley() {
    static const std::shared_ptr<const w::CloudGround> g = w::build_cloud_ground(valley_heights());
    return g;
}
w::ResolvedWeather fair() {
    w::ResolvedWeather r;
    r.present = true;
    r.cloud_coverage = 0.42f;
    r.cloud_density = 0.5f;
    r.cloud_altitude = 1500;
    r.cloud_type = 0.62f;
    r.wind_speed = 6;
    r.wind_direction = 0;   // towards +z, over the first ridge, the valley and the second one
    r.seed = 3;
    return r;
}
w::CloudGroundMap map_of(const w::ResolvedWeather& r, bool filled = false) {
    const std::array<std::int32_t, 2> wind = w::cloud_ground_wind(r.wind_speed, r.wind_direction);
    w::CloudGroundMap m = w::start_cloud_ground_map(valley(), wind[0], wind[1]);
    if (filled) w::fill_cloud_ground_map(m);
    return m;
}
w::CloudSky sky_at(const w::ResolvedWeather& r, const w::CloudGroundMap* map, double seconds) {
    const w::Vec3 wind = w::wind_vector(r.wind_speed, r.wind_direction), air = w::air_vector(r.wind_speed, r.wind_direction);
    return {r, {}, {-static_cast<double>(wind.x) * seconds, -static_cast<double>(wind.z) * seconds}, {-static_cast<double>(air.x) * seconds, -static_cast<double>(air.z) * seconds}, map};
}
bool same(const w::CloudOver& a, const w::CloudOver& b) { return a.cloud == b.cloud && a.base == b.base && a.top == b.top && a.coverage == b.coverage && a.gap == b.gap && a.stands == b.stands; }

// how often the peaks of both ridges stand in cloud over four hours
double share_in_cloud(const w::ResolvedWeather& r, const w::CloudGroundMap* map, bool& all_come_and_go) {
    int in = 0, looks = 0;
    all_come_and_go = true;
    for (int side = -1; side <= 1; side += 2)
        for (int k = -1; k <= 1; ++k) {
            const double x = 2600.0 * k, z = 3000.0 * side;
            const float peak = valley_height(x, z);
            int own = 0;
            for (int s = 0; s < 240; ++s) {
                const w::CloudOver o = w::cloud_over(sky_at(r, map, 60.0 * s), x, z);
                own += o.cloud && o.base < peak && o.top > peak ? 1 : 0;
            }
            in += own;
            looks += 240;
            all_come_and_go = all_come_and_go && own > 0 && own < 240;
        }
    return static_cast<double>(in) / looks;
}
}  // namespace

// without land, and with a strength of 0 over it, the sky is the flat one of cloud_altitude
JAGE_TEST(cloud_ground, a_strength_of_0_is_the_sky_without_land) {
    const Workers workers(4);
    w::ResolvedWeather r = fair();
    r.second_coverage = 0.6f;
    r.cloud_terrain = 0;
    const w::CloudGroundMap map = map_of(r);
    int clouds = 0, bases = 0;
    for (std::uint32_t layer = 0; layer < w::kCloudLayers; ++layer)
        for (int i = 0; i < 900; ++i) {
            const double x = -5800.0 + 400.0 * (i % 30), z = -5800.0 + 400.0 * (i / 30);
            const w::CloudOver off = w::cloud_over(sky_at(r, &map, 100), x, z, layer), flat = w::cloud_over(sky_at(r, nullptr, 100), x, z, layer);
            JAGE_CHECK(same(off, flat));
            clouds += off.cloud ? 1 : 0;
            const w::CloudTypeColumns types = layer == 0 ? w::cloud_type_columns(r.cloud_altitude, r.cloud_thickness) : w::cloud_type_columns(r.second_altitude, r.second_thickness);
            bases += off.base == w::cloud_type_column(types, layer == 0 ? r.cloud_type : r.second_type).base ? 1 : 0;
        }
    std::printf("clouds over %d of 1800 points\n", clouds);
    JAGE_CHECK(clouds > 500 && bases == 1800);
    const w::CloudShell off = w::cloud_shell(sky_at(r, &map, 0), 0, 0.54f, 0.7f), flat = w::cloud_shell(sky_at(r, nullptr, 0), 0, 0.54f, 0.7f);
    JAGE_CHECK(off.low == flat.low && off.high == flat.high);
}

// the default puts the peaks into cloud for a good part of the time, every one of them comes out again; a sky set over them stays there
JAGE_TEST(cloud_ground, peaks_stand_in_cloud_and_come_out_of_it) {
    const Workers workers(4);
    w::ResolvedWeather r = fair();
    const w::CloudGroundMap map = map_of(r);
    bool come_and_go = true, ignored = false;
    double with = 0, without = 0;
    for (std::uint32_t seed = 1; seed <= 4; ++seed) {
        r.seed = seed;
        r.cloud_terrain = 1;
        bool all = false;
        with += share_in_cloud(r, &map, all) / 4;
        come_and_go = come_and_go && all;
        r.cloud_terrain = 0;
        without += share_in_cloud(r, &map, ignored) / 4;
    }
    r = fair();
    r.cloud_altitude = 3200;
    r.cloud_peaks = 0;
    const double above = share_in_cloud(r, &map, ignored);
    r.cloud_peaks = 0.3f;
    const double far_above = share_in_cloud(r, &map, ignored);
    std::printf("peaks in cloud %.2f of the time, without the land %.2f, under a sky set at 3200 m %.2f and %.2f; %u caps, %u banners\n", with, without, above, far_above, map.caps, map.banners);
    JAGE_CHECK(with > 0.3 && with < 0.6 && come_and_go && without < 0.6 * with);
    JAGE_CHECK(above == 0 && far_above == 0);
    JAGE_CHECK(map.caps + map.banners >= 8);
    // a set height of the mountains' own: the peaks' share says how far down the clouds come
    float before = 1e9f;
    for (const float peaks : {0.1f, 0.3f, 0.5f, 0.7f}) {
        r = fair();
        r.cloud_altitude = 1800;
        r.cloud_peaks = peaks;
        const w::CloudGroundTexel at = w::cloud_ground_at(map, 0, -3000);
        const float base = w::cloud_place(&at, w::cloud_land(r, w::cloud_cover_at(r, {}, 0, -3000), 1, 0), r.cloud_coverage, 1800).base;
        JAGE_CHECK(base < before - 200.0f);
        before = base;
    }
}

// wind up a slope: more cover and a lower base there than behind the crest; from the other side the other way round
JAGE_TEST(cloud_ground, the_windward_slope_gets_more_cloud_and_a_lower_base) {
    const Workers workers(4);
    for (const float direction : {0.0f, 180.0f}) {
        w::ResolvedWeather r = fair();
        r.wind_direction = direction;
        const w::CloudGroundMap map = map_of(r);
        const double wind = direction == 0.0f ? 1.0 : -1.0;
        const w::CloudLand land = w::cloud_land(r, w::cloud_cover_at(r, {}, 0, 0), 1, 0);
        const w::CloudGroundTexel up = w::cloud_ground_at(map, 1300, 3000 - 900 * wind), down = w::cloud_ground_at(map, 1300, 3000 + 900 * wind);
        const w::CloudPlace a = w::cloud_place(&up, land, 0.42f, 1200), b = w::cloud_place(&down, land, 0.42f, 1200);
        std::printf("wind towards %.0f: lift %.2f and %.2f, cover %.2f and %.2f, base %.0f and %.0f m\n", static_cast<double>(direction), static_cast<double>(up.lift), static_cast<double>(down.lift),
                    static_cast<double>(a.coverage), static_cast<double>(b.coverage), static_cast<double>(a.base), static_cast<double>(b.base));
        JAGE_CHECK(up.lift > 0.4f && down.lift < -0.4f);
        JAGE_CHECK(a.coverage > b.coverage + 0.15f && a.base < b.base - 60.0f);
    }
}

// the underside of a cloud that hangs free is level, whatever ground lies under it, and neighbouring clouds do not share one height
JAGE_TEST(cloud_ground, a_free_clouds_underside_is_level) {
    const Workers workers(4);
    const w::ResolvedWeather r = fair();
    const w::CloudGroundMap map = map_of(r);
    const w::CloudSky sky = sky_at(r, &map, 0);
    const w::CloudLayer layer = w::cloud_layer(r, 0);
    float steepest = 0, low = 1e9f, high = -1e9f;
    int pairs = 0;
    for (int i = 0; i < 3600; ++i) {
        const double x = -5900.0 + 197.0 * (i % 60), z = -5900.0 + 197.0 * (i / 60);
        const w::WeatherMapTexel a = w::weather_map_texel(layer.map, x, z), b = w::weather_map_texel(layer.map, x + 100, z);
        const w::CloudBody p = w::cloud_body_at(sky, layer, x, z, x, z), q = w::cloud_body_at(sky, layer, x + 100, z, x + 100, z);
        // two points of one cloud, away from its seams and from the summits' clouds
        if (p.gap > 0 || q.gap > 0 || p.stands > 0 || q.stands > 0 || std::abs(a.centre_x - b.centre_x - 100.0f) > 1.0f || std::abs(a.level - b.level) > 1e-4f) continue;
        const w::CloudGroundTexel near_a = w::cloud_ground_at(map, x, z);
        if (near_a.reach < w::WeatherMap::kFar - 40.0f) continue;
        ++pairs;
        steepest = std::max(steepest, std::abs(p.base - q.base));
        low = std::min(low, p.base);
        high = std::max(high, p.base);
    }
    std::printf("%d pairs of points 100 m apart, their bases differ by %.2f m at most; the bases lie from %.0f to %.0f m\n", pairs, static_cast<double>(steepest), static_cast<double>(low), static_cast<double>(high));
    JAGE_CHECK(pairs > 200 && steepest < 1.0f);
    JAGE_CHECK(high - low > 250.0f);
}

// two machines: the same bytes from any number of workers, a point read without the bytes is the one read from them
JAGE_TEST(cloud_ground, every_machine_makes_the_same_map) {
    std::uint64_t hashes[2] = {}, grounds[2] = {};
    w::CloudGroundMap filled;
    for (int run = 0; run < 2; ++run) {
        const Workers workers(run == 0 ? 1 : 8);
        const std::shared_ptr<const w::CloudGround> g = w::build_cloud_ground(valley_heights());
        grounds[run] = jage::core::xxh64(g->ground.data(), g->ground.size() * 4, jage::core::xxh64(g->valley.data(), g->valley.size() * 4, jage::core::xxh64(g->relief.data(), g->relief.size() * 4)));
        const std::array<std::int32_t, 2> wind = w::cloud_ground_wind(7.3f, 33.0f);
        filled = w::start_cloud_ground_map(g, wind[0], wind[1]);
        w::fill_cloud_ground_map(filled);
        hashes[run] = filled.hash;
    }
    std::printf("map %016llx, lattice %016llx, %u x %u texels of %g m, gather %.3f\n", static_cast<unsigned long long>(hashes[0]), static_cast<unsigned long long>(grounds[0]), filled.width, filled.depth,
                filled.ground->texel, static_cast<double>(filled.gather));
    JAGE_CHECK(hashes[0] == hashes[1] && grounds[0] == grounds[1]);
    JAGE_CHECK(hashes[0] == 0x88ade80b0d581c67ull);
    JAGE_CHECK(filled.gather > 0.1f && filled.gather < w::CloudGroundMap::kGatherMost);
    const Workers workers(4);
    const w::CloudGroundMap bare = w::start_cloud_ground_map(filled.ground, filled.turn, filled.pace);
    for (int i = 0; i < 2000; ++i) {
        const double x = -8500.0 + 377.0 * (i % 45), z = -8500.0 + 379.0 * (i / 45);
        const w::CloudGroundTexel a = w::cloud_ground_at(filled, x, z), b = w::cloud_ground_at(bare, x, z);
        JAGE_CHECK(a.lift == b.lift && a.valley == b.valley && a.relief == b.relief && a.height == b.height && a.reach == b.reach && a.offset == b.offset && a.steep == b.steep && a.base == b.base && a.edge == b.edge);
    }
    // the camera and the order of the questions are no input; another terrain is another map
    const std::shared_ptr<const w::CloudGround> lower = w::build_cloud_ground(valley_heights(0.6f));
    w::CloudGroundMap other = w::start_cloud_ground_map(lower, filled.turn, filled.pace);
    w::fill_cloud_ground_map(other);
    JAGE_CHECK(other.hash != filled.hash && lower->highest < 1100.0f);
    // land without mountains does nothing
    const std::shared_ptr<const w::CloudGround> hills = w::build_cloud_ground(valley_heights(0.1f));
    const w::ResolvedWeather r = fair();
    const w::CloudGroundMap flat = w::start_cloud_ground_map(hills, filled.turn, filled.pace);
    for (int i = 0; i < 100; ++i) JAGE_CHECK(same(w::cloud_over(sky_at(r, &flat, 0), 113.0 * i, 57.0 * i), w::cloud_over(sky_at(r, nullptr, 0), 113.0 * i, 57.0 * i)));
}

// the march's shell holds every cloud the settings can make, and is not much wider than they need
JAGE_TEST(cloud_ground, the_shell_holds_every_cloud) {
    const Workers workers(4);
    struct Case { float cover, type, altitude, peaks, spread; w::CloudHeight above; };
    for (const Case& c : {Case{0.42f, 0.62f, 1500, 0.3f, 0, w::CloudHeight::Sea}, Case{0.8f, 0.9f, 3300, 0, 400, w::CloudHeight::Sea}, Case{1.0f, 0.2f, 1500, 0.25f, 0, w::CloudHeight::Sea},
                          Case{0.6f, 0.35f, 900, 0.6f, 600, w::CloudHeight::Ground}, Case{0.25f, 0.72f, 2200, 0.1f, 200, w::CloudHeight::Ground}}) {
        w::ResolvedWeather r = fair();
        r.cloud_coverage = c.cover;
        r.cloud_type = c.type;
        r.cloud_altitude = c.altitude;
        r.cloud_peaks = c.peaks;
        r.cloud_spread = c.spread;
        r.cloud_altitude_above = c.above;
        r.second_coverage = 0.7f;
        const w::CloudGroundMap map = map_of(r, true);
        for (std::uint32_t layer = 0; layer < w::kCloudLayers; ++layer) {
            const float type = layer == 0 ? r.cloud_type : r.second_type;
            const w::CloudShell shell = w::cloud_shell(sky_at(r, &map, 0), layer, type - 0.08f, type + 0.08f);
            float low = 1e9f, high = -1e9f;
            for (int i = 0; i < 6000; ++i) {
                const w::CloudBody b = [&] {
                    const double x = -7000.0 + 180.0 * (i % 78), z = -7000.0 + 180.0 * (i / 78), t = 377.0 * (i % 11);
                    const w::CloudSky sky = sky_at(r, &map, t);
                    return w::cloud_body_at(sky, w::cloud_layer(r, layer), x, z, x + sky.drift[0], z + sky.drift[1]);
                }();
                if (b.gap > 300.0f) continue;
                low = std::min(low, b.base);
                high = std::max(high, b.top);
            }
            std::printf("cover %.2f type %.2f layer %u: shell %.0f to %.0f m, clouds %.0f to %.0f m\n", static_cast<double>(c.cover), static_cast<double>(type), layer, static_cast<double>(shell.low),
                        static_cast<double>(shell.high), static_cast<double>(low), static_cast<double>(high));
            JAGE_CHECK(shell.low <= low + 0.01f && shell.high >= high - 0.01f);
            const w::CloudShell flat = w::cloud_shell(sky_at(r, nullptr, 0), layer, type - 0.08f, type + 0.08f);
            JAGE_CHECK(low - shell.low < 700.0f && shell.high < std::max(flat.high, high) + 1100.0f);
        }
    }
}

// the leap bound: from a point beside every cloud none is nearer than the gap the largest cover leaves
JAGE_TEST(cloud_ground, no_cloud_is_nearer_than_the_gap_says) {
    const Workers workers(4);
    const w::ResolvedWeather r = fair();
    const w::CloudGroundMap map = map_of(r, true);
    const w::CloudSky sky = sky_at(r, &map, 1500);
    const w::CloudLayer layer = w::cloud_layer(r, 0);
    const auto body = [&](double x, double z) { return w::cloud_body_at(sky, layer, x, z, x + sky.drift[0], z + sky.drift[1]); };
    int asked = 0, hit = 0, open = 0;
    double sum = 0, flat = 0;
    for (int i = 0; i < 1200; ++i) {
        const double x = -5500.0 + 320.0 * (i % 35), z = -5500.0 + 320.0 * (i / 35);
        const w::CloudBody b = body(x, z);
        const float alone = w::cloud_body_at(sky_at(r, nullptr, 1500), layer, x, z, x + sky.drift[0], z + sky.drift[1]).free;
        open += alone > 60.0f ? 1 : 0;
        flat += alone > 60.0f ? static_cast<double>(alone) : 0.0;
        if (b.free <= 60.0f) continue;
        ++asked;
        sum += static_cast<double>(b.free);
        for (int k = 0; k < 16; ++k) {
            const double a = 6.283185307179586 * k / 16;
            for (const double share : {0.5, 0.97}) {
                const double way = static_cast<double>(b.free) * share;
                hit += body(x + way * std::cos(a), z + way * std::sin(a)).gap <= 0 ? 1 : 0;
            }
        }
    }
    std::printf("%d free points, %d of their circles touch a cloud, the mean way %.0f m; without land %d and %.0f m\n", asked, hit, sum / asked, open, flat / open);
    JAGE_CHECK(asked > 200 && hit == 0);
}

// Bug: at 5 m/s most caps on sharp summits became banners in one step of the wind
JAGE_TEST(cloud_ground, a_freshening_wind_draws_the_caps_out_without_a_jump) {
    const Workers workers(4);
    const std::shared_ptr<const w::CloudGround> steep = w::build_cloud_ground(valley_heights(1.6f));
    std::vector<float> first, last;
    float worst = 0;
    std::uint32_t caps = 0, banners = 0;
    for (std::int32_t pace = 16; pace <= 40; ++pace) {
        const w::CloudGroundMap m = w::start_cloud_ground_map(steep, 0, pace);
        std::vector<float> now;
        for (const w::CloudGround::Summit& s : steep->summits)
            for (int i = -3; i <= 9; ++i) for (int j = -4; j <= 4; ++j) now.push_back(std::min(w::cloud_ground_at(m, s.x + 250.0 * j, s.z + 250.0 * i).reach, 3000.0f));
        for (std::size_t k = 0; k < last.size(); ++k) worst = std::max(worst, std::abs(now[k] - last[k]));
        if (pace == 16) { first = now; caps = m.caps; }
        banners = m.banners;
        last = std::move(now);
    }
    float whole = 0;
    for (std::size_t k = 0; k < last.size(); ++k) whole = std::max(whole, std::abs(last[k] - first[k]));
    std::printf("%u caps at 4 m/s, %u banners at 10 m/s: the outline moves by %.0f m in all, by %.0f m at most for a quarter of a m/s\n", caps, banners, static_cast<double>(whole), static_cast<double>(worst));
    JAGE_CHECK(caps == steep->summits.size() && banners > 0);
    JAGE_CHECK(whole > 700.0f && worst < 0.25f * whole);
}

// a change from high to low clouds over one minute has no step in it, nor has the day's rise
JAGE_TEST(cloud_ground, a_change_of_height_over_a_minute_has_no_jump) {
    const Workers workers(4);
    w::link_weather_components();
    ecs::World world;
    w::Weather& we = *world.get<w::Weather>(world.create<w::Weather>());
    we.preset = we.target = w::WeatherPreset::Custom;
    we.cloud_coverage = 1.0f;      // closed, so a base stands over every point
    we.cloud_type = 0.62f;
    we.wind_speed = 0;
    we.cloud_altitude = 3400;
    we.target_altitude = 900;
    we.transition_seconds = 60;
    we.transition_start = 0;
    w::set_cloud_ground(world, valley());
    for (const double z : {0.0, 3000.0}) {
        float last = 0, first = 0, worst = 0;
        for (std::uint64_t step = 0; step <= 61 * 60; ++step) {
            const w::CloudMoment m = w::cloud_moment(world, step, 60);
            const float base = w::cloud_base_at(m.sky(), 100, z);
            if (step == 0) first = base;
            else worst = std::max(worst, std::abs(base - last));
            last = base;
        }
        std::printf("z %.0f: base from %.0f to %.0f m in a minute, at most %.2f m a step of 1/60 s\n", z, static_cast<double>(first), static_cast<double>(last), static_cast<double>(worst));
        JAGE_CHECK(first > 3000.0f && last < 1100.0f && worst < 4.0f * (first - last) / 3600.0f);
    }
    // the same when only the height is another one and the presets are not Custom
    we.preset = we.target = w::WeatherPreset::Scattered;
    JAGE_CHECK(w::cloud_moment(world, 0, 60).weather.cloud_altitude == 3400 && w::cloud_moment(world, 1800, 60).weather.cloud_altitude == 2150 && w::cloud_moment(world, 3600, 60).weather.cloud_altitude == 900);
    // the day: low in the morning, highest at 15:00
    we.transition_seconds = 0;
    we.cloud_day_rise = 600;
    w::Sky& sky = *world.get<w::Sky>(world.create<w::Sky>());
    const auto altitude = [&](float hour) { sky.time_of_day = hour; return w::cloud_moment(world, 0, 60).weather.cloud_altitude; };
    JAGE_CHECK(altitude(5) == 3400 && altitude(7) == 3400 && altitude(15) == 4000 && altitude(11) > 3650 && altitude(11) < 3750 && altitude(23) < 3700);
    float worst = 0, last = w::cloud_day_share(0);
    for (int i = 1; i <= 2400; ++i) { const float s = w::cloud_day_share(0.01 * i); worst = std::max(worst, std::abs(s - last)); last = s; }
    JAGE_CHECK(worst < 0.0025f);
}

// a zone and a region give their place a height of its own, blended over their edge
JAGE_TEST(cloud_ground, a_zone_and_a_region_have_a_height_of_their_own) {
    const Workers workers(4);
    w::link_weather_components();
    jage::scene::link_builtin_components();
    ecs::World world;
    w::Weather& we = *world.get<w::Weather>(world.create<w::Weather>());
    we.preset = we.target = w::WeatherPreset::Custom;
    we.cloud_coverage = 1.0f;
    we.cloud_type = 0.62f;
    we.cloud_altitude = 2000;
    const ecs::Entity e = world.create<jage::scene::Transform, w::WeatherZone>();
    w::WeatherZone& z = *world.get<w::WeatherZone>(e);
    z.size = {6000, 6000, 6000};
    z.blend = 1500;
    z.preset = z.target = w::WeatherPreset::Custom;
    z.cloud_coverage = 1.0f;
    const auto base = [&](double x) { return w::cloud_base_at(w::cloud_moment(world, 0, 60).sky(), x, 0); };
    const float outside = base(9000);
    JAGE_CHECK(std::abs(base(0) - outside) < 60.0f);   // no height of its own: the world's
    z.cloud_altitude = 800;
    const float inside = base(0);
    std::printf("base %.0f m in the zone, %.0f m outside\n", static_cast<double>(inside), static_cast<double>(outside));
    JAGE_CHECK(outside > 1850.0f && inside < 850.0f && std::abs(base(9000) - outside) < 0.01f);
    float last = inside;
    for (int i = 0; i <= 40; ++i) { const float b = base(1000.0 + 60.0 * i); JAGE_CHECK(b > last - 25.0f && b < last + 130.0f); last = b; }
    // its transition moves it, its own hold on the land and share of the peaks reach the sky as well
    z.target_altitude = 1600;
    z.transition_seconds = 10;
    JAGE_CHECK(w::zone_weather(z, we, 300, 60, false).cloud_altitude == 1200 && w::zone_weather(z, we, 600, 60, false).cloud_altitude == 1600);
    z.cloud_terrain = 0.25f;
    z.cloud_peaks = 0.75f;
    const w::CloudMoment m = w::cloud_moment(world, 600, 60);
    const w::CloudCover in = w::cloud_cover_at(m.weather, m.zones, 0, 0), out = w::cloud_cover_at(m.weather, m.zones, 9000, 0);
    JAGE_CHECK(in.terrain == 0.25f && in.peaks == 0.75f && out.terrain == 1.0f && out.peaks == we.cloud_peaks && in.rise == 0.8f && out.rise == 1.0f);
    // a region: its height, its hold on the land and its peaks where the viewer stands, the world's where it names none
    w::RegionBlend blend;
    blend.present = true;
    blend.coverage = 1;
    blend.layers.push_back({e, {}, 1.0});
    const auto seen = [&] { w::ResolvedWeather r = w::resolve(we, 600, 60); blend.apply(r); return r; };
    JAGE_CHECK(seen().cloud_altitude == 2000 && seen().cloud_terrain == 1.0f && seen().cloud_peaks == we.cloud_peaks);
    w::EnvironmentRegion& look = blend.layers[0].look;
    look.cloud_altitude = 700;
    look.cloud_terrain = 0.5f;
    look.cloud_peaks = 0.6f;
    JAGE_CHECK(seen().cloud_altitude == 700 && seen().cloud_terrain == 0.5f && seen().cloud_peaks == 0.6f);
}

// a second layer stands over or under the first one at a height, a cover and a type of its own; each can be off
JAGE_TEST(cloud_ground, two_layers_stand_at_once) {
    const Workers workers(4);
    w::ResolvedWeather r = fair();
    r.cloud_type = 0.2f;
    r.cloud_altitude = 1700;
    r.cloud_peaks = 0.5f;
    r.second_coverage = 0.85f;
    r.second_altitude = 4200;
    const w::CloudGroundMap map = map_of(r);
    int low = 0, high = 0, both = 0, apart = 0;
    for (int i = 0; i < 2500; ++i) {
        const double x = -6000.0 + 240.0 * (i % 50), z = -6000.0 + 240.0 * (i / 50);
        const w::CloudSky sky = sky_at(r, &map, 0);
        const w::CloudOver a = w::cloud_over(sky, x, z, 0), b = w::cloud_over(sky, x, z, 1);
        low += a.cloud ? 1 : 0;
        high += b.cloud ? 1 : 0;
        both += a.cloud && b.cloud ? 1 : 0;
        apart += a.top < b.base ? 1 : 0;
        JAGE_CHECK(w::cloud_base_at(sky, x, z) == (a.cloud || !b.cloud ? a.base : b.base));
    }
    std::printf("low %d, high %d, both %d of 2500 points, apart %d\n", low, high, both, apart);
    JAGE_CHECK(low > 500 && high > 1700 && both > 300 && apart == 2500);
    r.cloud_coverage = 0;
    for (int i = 0; i < 200; ++i) {
        const w::CloudOver a = w::cloud_over(sky_at(r, &map, 0), 97.0 * i, 31.0 * i, 0);
        JAGE_CHECK(!a.cloud);
    }
}

// the clouds' way is the transition's own wind, whole at any step without the steps before it
JAGE_TEST(cloud_ground, the_way_of_the_wind_follows_a_transition) {
    w::Weather we;
    we.preset = w::WeatherPreset::Clear;
    we.target = w::WeatherPreset::Storm;
    we.wind_direction = 40;
    we.transition_start = 600;
    we.transition_seconds = 30;
    double x = 0, z = 0, worst = 0;
    for (std::uint64_t step = 0; step < 60 * 60; ++step) {
        const std::array<double, 2> way = w::wind_way(we, nullptr, static_cast<double>(step) / 60.0, 60).wind;
        worst = std::max(worst, std::hypot(way[0] - x, way[1] - z));
        const w::ResolvedWeather r = w::resolve(we, step, 60);
        const w::Vec3 v = w::wind_vector(r.wind_speed, r.wind_direction);
        x += static_cast<double>(v.x) / 60.0;
        z += static_cast<double>(v.z) / 60.0;
    }
    std::printf("the way after a minute %.0f m, off the sum over the steps by %.2f m at most\n", std::hypot(x, z), worst);
    JAGE_CHECK(std::hypot(x, z) > 700 && worst < 1.5);
}

// Acceptance (manual 38, "Rain from the clouds"): over mountains the rain falls under the clouds the land makes there, and the weather at a place says so,
// the same to a machine that joined
JAGE_TEST(cloud_ground, the_rain_falls_under_the_clouds_the_land_makes) {
    const Workers workers(4);
    ecs::World server, joined;
    w::Weather we;
    we.preset = w::WeatherPreset::Custom;
    we.cloud_coverage = 0.5f;
    we.cloud_type = 0.8f;
    we.rain = 1;
    we.wind_speed = 0;
    for (ecs::World* world : {&server, &joined}) {
        *world->get<w::Weather>(world->create<w::Weather>()) = we;
        w::set_cloud_ground(*world, valley());
    }
    const w::CloudMoment m = w::cloud_moment(server, 36000, 60);
    const w::CloudSky sky = m.sky();
    w::CloudSky level = sky;
    level.ground = nullptr;
    JAGE_CHECK(sky.ground != nullptr);
    int wet = 0, cloudless = 0, high[2] = {0, 0}, moved = 0;
    for (int k = 0; k < 60; ++k)
        for (int i = 0; i < 60; ++i) {
            const double x = i * 200.0 - 5900, z = k * 200.0 - 5900;
            const w::Vec3 at{static_cast<float>(x), 0, static_cast<float>(z)};
            const float here = w::rain_here(sky, sky.weather, at), before = w::rain_here(level, level.weather, at);
            JAGE_CHECK(w::resolve(server, 36000, 60, at).rain == here && w::resolve(joined, 36000, 60, at).rain == here);
            moved += (here > 0.2f) != (before > 0.2f) ? 1 : 0;
            if (here > 0.2f) {
                ++wet;
                // a standing cloud's rim may cut into the drifting one's
                cloudless += w::cloud_over(sky, x, z).gap > 250 ? 1 : 0;
            }
            if (valley_height(x, z) > 900) { high[0] += here > 0.2f ? 1 : 0; high[1] += before > 0.2f ? 1 : 0; }
        }
    std::printf("    rain on %d of 3600 places, %d of them without a cloud; on the high ground %d, without the land %d; at %d places it rains in one of the two alone\n", wet, cloudless, high[0], high[1], moved);
    JAGE_CHECK(wet > 100 && cloudless == 0 && high[0] > high[1] && moved > 20);
}
