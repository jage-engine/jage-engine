// The frame a renderer reads, the table cache, the CLI twin (`jage weather`, MCP `cli.weather`) and the test-scene probe (manual 38).
#include <algorithm>
#include <atomic>
#include <iterator>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "numeric_options.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"
#include "jage/weather/rain.hpp"

namespace jage::weather {

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::mutex g_tables_mutex;
// by the atmosphere, with the call that last asked for it: the least recently asked goes first
struct Kept { std::shared_ptr<const AtmosphereTables> tables; std::uint64_t used = 0; };
std::map<std::uint64_t, Kept> g_tables;
std::uint64_t g_calls = 0;
// tables a worker builds ahead of their stair: kept until a later call finds their counter done
struct Building { jobs::Counter done; std::shared_ptr<const AtmosphereTables> tables; std::atomic<std::thread::id> builder{}; };
std::map<std::uint64_t, std::shared_ptr<Building>> g_building;
std::atomic<std::uint32_t> g_frame_builds{0}, g_frame_waits{0}, g_prefetched{0};

// field by field, never the padding after a Vec3; the binding names every member, so a new one does not compile until it is keyed
std::uint64_t atmosphere_key(const Atmosphere& a) {
    const auto& [pr, tr, rs, rh, ms, ma, mh, mg, hz, mt, oa, oc, ow, ga, fl, flh, fla] = a;
    const double fields[] = {pr, tr, static_cast<double>(rs.x), static_cast<double>(rs.y), static_cast<double>(rs.z), rh, ms, ma, mh, mg, hz, static_cast<double>(mt.x),
                             static_cast<double>(mt.y), static_cast<double>(mt.z), static_cast<double>(oa.x), static_cast<double>(oa.y), static_cast<double>(oa.z), oc, ow,
                             static_cast<double>(ga.x), static_cast<double>(ga.y), static_cast<double>(ga.z), fl, flh, fla};
    return core::xxh64(fields, sizeof fields, 0x5EA7);
}

void keep(std::uint64_t key, std::shared_ptr<const AtmosphereTables> t) {
    if (g_tables.contains(key)) return;
    if (g_tables.size() >= 8) g_tables.erase(std::min_element(g_tables.begin(), g_tables.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; }));
    g_tables[key] = Kept{std::move(t), ++g_calls};
}
void drop_finished() {
    for (auto it = g_building.begin(); it != g_building.end();) it = it->second->done.done() ? g_building.erase(it) : std::next(it);
}
}  // namespace

std::uint64_t atmosphere_cache_key(const Atmosphere& a) { return atmosphere_key(a); }

std::shared_ptr<const AtmosphereTables> cached_tables(const Atmosphere& a) {
    const std::uint64_t key = atmosphere_key(a);
    std::shared_ptr<Building> pending;
    {
        std::lock_guard lock(g_tables_mutex);
        const auto it = g_tables.find(key);
        if (it != g_tables.end()) { it->second.used = ++g_calls; return it->second.tables; }
        if (const auto b = g_building.find(key); b != g_building.end()) pending = b->second;
    }
    // on the way: the caller waits for it (or runs it, when it is still queued) rather than building it twice, unless it is beneath it
    if (pending && pending->builder.load(std::memory_order_acquire) != std::this_thread::get_id()) {
        if (!pending->done.done()) g_frame_waits.fetch_add(1, std::memory_order_relaxed);
        jobs::wait(pending->done);
        return pending->tables;
    }
    g_frame_builds.fetch_add(1, std::memory_order_relaxed);
    auto built = std::make_shared<const AtmosphereTables>(build_tables(a));
    std::lock_guard lock(g_tables_mutex);
    keep(key, built);
    return built;
}

std::shared_ptr<const AtmosphereTables> ready_tables(const Atmosphere& a) {
    const std::uint64_t key = atmosphere_key(a);
    std::lock_guard lock(g_tables_mutex);
    const auto it = g_tables.find(key);
    if (it == g_tables.end()) return {};
    it->second.used = ++g_calls;
    return it->second.tables;
}

void prefetch_tables(const Atmosphere& a) {
    if (!jobs::started()) return;
    const std::uint64_t key = atmosphere_key(a);
    std::shared_ptr<Building> b;
    {
        std::lock_guard lock(g_tables_mutex);
        drop_finished();
        if (const auto it = g_tables.find(key); it != g_tables.end()) { it->second.used = ++g_calls; return; }
        if (g_building.contains(key)) return;
        b = std::make_shared<Building>();
        g_building[key] = b;
    }
    jobs::JobDesc job{"weather.prefetch_tables", "weather", [b, a, key] {
        b->builder.store(std::this_thread::get_id(), std::memory_order_release);
        auto built = std::make_shared<const AtmosphereTables>(build_tables(a));
        std::lock_guard lock(g_tables_mutex);
        b->tables = built;
        keep(key, std::move(built));
    }, &b->done};
    job.background = true;
    g_prefetched.fetch_add(1, std::memory_order_relaxed);
    jobs::run(std::move(job));
}

std::uint32_t tables_prefetched() noexcept { return g_prefetched.load(std::memory_order_relaxed); }
std::uint32_t tables_built_in_frame() noexcept { return g_frame_builds.load(std::memory_order_relaxed); }
std::uint32_t tables_waited_in_frame() noexcept { return g_frame_waits.load(std::memory_order_relaxed); }

Frame resolved_frame(const Sky* sky, const ResolvedWeather& weather, const ResolvedWeather& stepped, std::uint64_t step,
                     std::uint32_t base_hz, double seconds, float ev100, const AtmosphereTables* supplied) {
    Frame f;
    f.seconds = seconds;
    f.resolved = weather;
    f.weather = weather.present;
    if (sky == nullptr) return f;
    f.sky = true;
    f.hours = hours_at(*sky, step, base_hz);
    f.sun = sun_direction(*sky, f.hours);
    f.moon = moon_direction(*sky, f.hours);
    f.display = display_scale(std::isnan(ev100) ? sky->exposure_ev100 : ev100);
    const std::shared_ptr<const AtmosphereTables> owned = supplied ? nullptr : cached_tables(atmosphere_of(*sky, stepped));
    const AtmosphereTables& t = supplied ? *supplied : *owned;
    const Vec3 ts = transmittance_towards(t, 2, f.sun), tm = transmittance_towards(t, 2, f.moon);
    const float lit = f.weather ? f.resolved.lighting : 1.0f;
    const float sun = sky->sun_illuminance * f.display * lit, moon = sky->moon_illuminance * moon_brightness(moon_phase_angle(f.sun, f.moon)) * f.display * lit;
    f.sun_color = {ts.x * sun, ts.y * sun, ts.z * sun};
    f.moon_color = {tm.x * moon, tm.y * moon, tm.z * moon};
    // the haze by both bodies: under a moon the night's fog, rain and low ambient keep its light
    const float moon_lux = sky->moon_illuminance * moon_brightness(moon_phase_angle(f.sun, f.moon)) * moon_sky_share(*sky);
    const Vec3 hs = horizon_haze(t, 2, f.sun, sky->sun_illuminance, cloud_shade(stepped)), hm = horizon_haze(t, 2, f.moon, moon_lux, cloud_shade(stepped));
    const Vec3 hz{hs.x + hm.x, hs.y + hm.y, hs.z + hm.z};
    const float k = f.display * 3.14159265f;
    f.haze = {hz.x * k, hz.y * k, hz.z * k};
    return f;
}

namespace {
Frame make_frame(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds, bool staircase, float ev100) {
    const Weather* w = find_weather(world);
    const auto weather = w ? resolve(*w, step, base_hz) : ResolvedWeather{};
    const auto stepped = w && staircase ? resolve_quantized(*w, step, base_hz) : weather;
    return resolved_frame(find_sky(world), weather, stepped, step, base_hz, seconds, ev100);
}
}  // namespace

Frame frame(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds) { return make_frame(world, step, base_hz, seconds, false, std::nanf("")); }
Frame frame_staircase(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds, float exposure_ev100) { return make_frame(world, step, base_hz, seconds, true, exposure_ev100); }

namespace {

float luminance(Vec3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

}  // namespace

ProbeReport run_probe() {
    link_weather_components();
    ProbeReport r;
    std::uint64_t h = 0;
    // a transition Clear to Storm over 60 s at 30 Hz: the resolved values and the staircase
    Weather w;
    w.target = WeatherPreset::Storm;
    w.transition_seconds = 60;
    w.transition_start = 30;
    for (std::uint64_t step = 0; step <= 30 * 70; step += 45) {
        const ResolvedWeather a = resolve(w, step, 30), q = resolve_quantized(w, step, 30);
        const Vec3 wind = wind_at(a, static_cast<double>(step) / 30.0);
        h = core::xxh64(&a.wind_speed, sizeof(float) * 9, h);
        h = core::xxh64(&q.wind_speed, sizeof(float), h);
        h = core::xxh64(&wind, sizeof wind, h);
    }
    // the sky at the hours of a day
    Sky sky;
    const std::int64_t t0 = platform::monotonic_ns();
    const AtmosphereTables t = build_tables(atmosphere_of(sky, ResolvedWeather{}));
    r.build_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    h = core::xxh64(t.transmittance.data(), t.transmittance.size() * sizeof(Vec3), h);
    h = core::xxh64(t.multiple.data(), t.multiple.size() * sizeof(Vec3), h);
    h = core::xxh64(t.moments.data(), t.moments.size() * sizeof(AtmosphereTables::Moments), h);
    const Vec3 noon = sun_direction(sky, 12.0);
    const Vec3 ts = transmittance_towards(t, 2, noon);
    r.noon_illuminance = luminance(ts) * sky.sun_illuminance * noon.y;
    r.zenith_luminance = luminance(sky_luminance(t, 2, {0, 1, 0}, noon, sky.sun_illuminance));
    const Vec3 dusk = sun_direction(sky, 17.85);
    const Vec3 td = transmittance_towards(t, 2, dusk);
    r.sunset_red_ratio = td.z > 0 ? td.x / td.z : 0;
    const std::int64_t t1 = platform::monotonic_ns();
    const SkyView v = build_sky_view(t, 2, noon, sky.sun_illuminance, moon_direction(sky, 12.0), sky.moon_illuminance);
    r.view_ms = static_cast<double>(platform::monotonic_ns() - t1) / 1e6;
    h = core::xxh64(v.luminance.data(), v.luminance.size() * sizeof(Vec3), h);
    for (int hour = 0; hour < 24; hour += 3) {
        const Vec3 s = sun_direction(sky, hour);
        h = core::xxh64(&s, sizeof s, h);
    }
    r.hash = h;
    return r;
}

ZoneProbeReport run_zone_probe(std::uint32_t count) {
    link_weather_components();
    scene::link_builtin_components();
    ZoneProbeReport r;
    r.zones = count;
    ecs::World world;
    Weather& we = *world.get<Weather>(world.create<Weather>());
    we.preset = WeatherPreset::Custom;
    we.wind_speed = 6;
    we.wind_direction = 40;
    we.fog_density = 0.0003f;
    we.cloud_coverage = 0.35f;
    // the zones 400 m wide, 300 m apart along x with a blend of 60 m: windier, wetter, foggier and cloudier than the world
    constexpr float kSpacing = 700, kWidth = 400, kBlend = 60;
    for (std::uint32_t i = 0; i < count; ++i) {
        const ecs::Entity e = world.create<scene::Transform, WeatherZone>();
        world.get<scene::Transform>(e)->position = {kSpacing * static_cast<float>(i), 0, 0};
        WeatherZone& z = *world.get<WeatherZone>(e);
        z.size = {kWidth, 400, 2000};
        z.blend = kBlend;
        z.preset = WeatherPreset::Custom;
        z.wind_speed = 14;
        z.wind_direction = 40;
        z.cloud_coverage = 0.9f;
        z.cloud_density = 0.8f;
        z.rain = 0.8f;
        z.fog_density = 0.006f;
    }
    const ResolvedWeather outside = resolve(world, 0, 30);
    const float span = kSpacing * static_cast<float>(std::max(1u, count));
    constexpr std::uint32_t kPoints = 1024;
    r.points = kPoints;
    const auto at = [&](std::uint32_t i) { return Vec3{-kWidth + span * static_cast<float>(i) / static_cast<float>(kPoints), 1, 0}; };
    std::uint64_t first = 0;
    for (int run = 0; run < 2; ++run) {
        std::uint64_t h = 0;
        for (std::uint32_t i = 0; i < kPoints; ++i) {
            const ResolvedWeather p = resolve(world, 0, 30, at(i));
            const float v[9] = {p.wind_speed, p.wind_direction, p.gustiness, p.cloud_coverage, p.cloud_density, p.rain, p.fog_density, p.cirrus, p.lighting};
            h = core::xxh64(v, sizeof v, h);
        }
        if (run == 0) first = h;
        else r.hash = h == first ? h : 0;
    }
    // inside every zone its values, halfway between two the world's, and each value moving one way across a blend
    r.inside = r.outside = r.monotonic = true;
    for (std::uint32_t i = 0; i < count; ++i) {
        const float cx = kSpacing * static_cast<float>(i);
        const ResolvedWeather in = resolve(world, 0, 30, {cx, 1, 0}), out = resolve(world, 0, 30, {cx + kSpacing / 2, 1, 0});
        r.inside = r.inside && in.wind_speed == 14 && in.rain == 0.8f && in.fog_density == 0.006f && in.cloud_coverage == 0.9f;
        r.outside = r.outside && out.wind_speed == outside.wind_speed && out.fog_density == outside.fog_density && out.rain == outside.rain;
        float last = outside.wind_speed;
        for (int k = 0; k <= 120; ++k) {
            const ResolvedWeather b = resolve(world, 0, 30, {cx + kWidth / 2 + 10 - static_cast<float>(k) * 0.75f, 1, 0});
            r.monotonic = r.monotonic && b.wind_speed >= last;
            last = b.wind_speed;
        }
    }
    // the cost: resolve at a position as a script calls it, the zones' query a frame makes, blend_zones per point and zone
    const auto time_us = [](auto&& fn, std::uint32_t reps) {
        const std::int64_t t0 = platform::monotonic_ns();
        for (std::uint32_t k = 0; k < reps; ++k) fn(k);
        return static_cast<double>(platform::monotonic_ns() - t0) / 1e3 / static_cast<double>(reps);
    };
    float sink = 0;
    r.resolve_us = time_us([&](std::uint32_t k) { sink += resolve(world, 0, 30, at(k % kPoints)).wind_speed; }, 4096);
    r.zones_at_us = time_us([&](std::uint32_t) { sink += static_cast<float>(zones_at(world, 0, 30, false).size()); }, 4096);
    const std::vector<ResolvedZone> zones = zones_at(world, 0, 30, false);
    const double blend_us = time_us([&](std::uint32_t k) { sink += blend_zones(outside, zones, at(k % kPoints)).wind_speed; }, 65536);
    r.blend_ns_per_zone = count > 0 ? blend_us * 1e3 / static_cast<double>(count) : 0;
    if (sink < 0) r.hash ^= 1;  // keeps the timed calls
    return r;
}

namespace {
// the layer's column per unit density by brute force: 1 m midpoints along the exact ray over the sphere until 40 scale heights up
double column_march(const Atmosphere& a, double altitude, Vec3 d) {
    const double r = a.planet_radius + altitude, len = std::sqrt(static_cast<double>(d.x * d.x + d.y * d.y + d.z * d.z)), mu = static_cast<double>(d.y) / len;
    double sum = 0;
    for (double t = 0.5;; t += 1.0) {
        const double h = std::sqrt(r * r + t * t + 2.0 * r * mu * t) - a.planet_radius;
        if (h < 0) return 0.0;
        if (h > 40.0 * a.fog_layer_height && t * mu > -r) return sum;
        sum += std::exp(-h / a.fog_layer_height);
    }
}
// the same over [s0, s1] of a ray with zenith cosine mu: 1 m midpoints (the last one shorter); -1 when a point lies under the ground
double span_march(const Atmosphere& a, double altitude, double mu, double s0, double s1) {
    const double r = a.planet_radius + altitude;
    double sum = 0;
    for (double t = s0; t < s1; t += 1.0) {
        const double dt = std::min(1.0, s1 - t), m = t + 0.5 * dt;
        const double h = std::sqrt(r * r + m * m + 2.0 * r * mu * m) - a.planet_radius;
        if (h < 0) return -1.0;
        sum += std::exp(-h / a.fog_layer_height) * dt;
    }
    return sum;
}
}  // namespace

FogLayerReport run_fog_layer_probe() {
    link_weather_components();
    FogLayerReport rep;
    Sky sky;
    const Vec3 sun = sun_direction(sky, 10.0);
    ResolvedWeather clear, layer, haze;
    clear.present = layer.present = haze.present = true;
    clear.fog_density = layer.fog_density = 0.0002f;
    layer.fog_layer_density = 0.0039f;
    layer.fog_layer_height = 150;
    haze.fog_density = 0.0039f;
    const Atmosphere ca = atmosphere_of(sky, clear), la = atmosphere_of(sky, layer), ha = atmosphere_of(sky, haze);
    const auto ms = [](std::int64_t t0) { return static_cast<double>(platform::monotonic_ns() - t0) / 1e6; };
    std::int64_t t0 = platform::monotonic_ns();
    const AtmosphereTables ct = build_tables(ca);
    rep.clear_build_ms = ms(t0);
    t0 = platform::monotonic_ns();
    const AtmosphereTables lt = build_tables(la);
    rep.layer_build_ms = ms(t0);
    const AtmosphereTables ht = build_tables(ha), again = build_tables(la);
    // the tables and the sky view hashed; a second build must give the same bits
    t0 = platform::monotonic_ns();
    const SkyView v = build_sky_view(lt, 2, sun, sky.sun_illuminance, moon_direction(sky, 10.0), sky.moon_illuminance);
    rep.layer_view_ms = ms(t0);
    const SkyView w = build_sky_view(again, 2, sun, sky.sun_illuminance, moon_direction(sky, 10.0), sky.moon_illuminance);
    std::uint64_t h = 0, g = 0;
    for (const auto* tables : {&lt, &again}) {
        std::uint64_t& x = tables == &lt ? h : g;
        x = core::xxh64(tables->transmittance.data(), tables->transmittance.size() * sizeof(Vec3), x);
        x = core::xxh64(tables->multiple.data(), tables->multiple.size() * sizeof(Vec3), x);
    }
    h = core::xxh64(v.luminance.data(), v.luminance.size() * sizeof(Vec3), h);
    g = core::xxh64(w.luminance.data(), w.luminance.size() * sizeof(Vec3), g);
    rep.hash = h == g ? h : 0;
    rep.visibility_m = visibility(la, 2);
    rep.haze_visibility_m = visibility(ha, 2);
    // the closed form against the march: up, slanted, grazing, level and dipping rays from inside, at the top of and above the layer
    for (const double alt : {2.0, 150.0, 1000.0}) {
        for (const double deg : {90.0, 45.0, 10.0, 3.0, 1.0, 0.3, 0.0, -0.2, -1.0}) {
            const double e = deg * 3.14159265358979323846 / 180.0;
            const Vec3 d{static_cast<float>(std::cos(e)), static_cast<float>(std::sin(e)), 0};
            const double closed = fog_layer_column(la, alt, d), brute = column_march(la, alt, d);
            const double err = brute > 0 ? std::fabs(closed - brute) / brute : std::fabs(closed);
            rep.column_error = std::max(rep.column_error, err);
        }
    }
    // the span against the march: finite spans of the same rays, a 2 m one among them (the closed form's short-step branch)
    constexpr double spans[][2] = {{0, 40}, {0, 700}, {300, 1300}, {10, 12}, {5000, 5002}, {0, 10000}};
    for (const double alt : {2.0, 150.0, 1000.0}) {
        for (const double deg : {90.0, 45.0, 10.0, 1.0, 0.0, -1.0}) {
            const double e = deg * 3.14159265358979323846 / 180.0, mu = std::sin(e);
            for (const auto& sp : spans) {
                const double closed = fog_layer_span(la, alt, mu, sp[0], sp[1]), brute = span_march(la, alt, mu, sp[0], sp[1]);
                if (brute > 1e-9) rep.span_error = std::max(rep.span_error, std::fabs(closed - brute) / brute);
            }
        }
    }
    // the light on a level surface: the sun through the medium on the surface plus the sky over the hemisphere
    const auto lux = [&](const AtmosphereTables& t, float alt) {
        return luminance(transmittance_towards(t, alt, sun)) * sky.sun_illuminance * std::max(0.0f, sun.y) + luminance(sky_irradiance(t, alt, sun, sky.sun_illuminance));
    };
    rep.clear_lux = lux(ct, 2);
    rep.layer_lux = lux(lt, 2);
    rep.haze_lux = lux(ht, 2);
    const float clear_sun = luminance(transmittance_towards(ct, 2, sun));
    rep.layer_sun = luminance(transmittance_towards(lt, 2, sun)) / clear_sun;
    rep.haze_sun = luminance(transmittance_towards(ht, 2, sun)) / clear_sun;
    rep.above_sun = luminance(transmittance_towards(lt, 1000, sun)) / luminance(transmittance_towards(ct, 1000, sun));
    rep.above_zenith = luminance(sky_luminance(lt, 1000, {0, 1, 0}, sun, sky.sun_illuminance)) / luminance(sky_luminance(ct, 1000, {0, 1, 0}, sun, sky.sun_illuminance));
    rep.above_sky = luminance(sky_irradiance(lt, 1000, sun, sky.sun_illuminance)) / luminance(sky_irradiance(ct, 1000, sun, sky.sun_illuminance));
    return rep;
}

namespace {

// the zones resolve alike twice, answer their values inside, the world's outside and move one way across their blend
bool probe_zones() {
    const ZoneProbeReport r = run_zone_probe(4);
    if (r.hash == 0) { core::emit(core::Severity::Error, "weather", "two runs of the weather zones probe differ"); return false; }
    if (!r.inside || !r.outside) { core::emit(core::Severity::Error, "weather", "a weather zone's values inside it or the world's outside are not exact"); return false; }
    if (!r.monotonic) { core::emit(core::Severity::Error, "weather", "the wind is not monotonic across a weather zone's blend"); return false; }
    return true;
}

std::string hex(std::uint64_t v) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }
Value vec(Vec3 v) { return Value(Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }
std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }
bool preset_from(std::string_view s, WeatherPreset& p) {
    constexpr std::string_view names[] = {"clear", "overcast", "rain", "storm", "custom", "scattered"};
    for (std::size_t i = 0; i < 6; ++i) if (s == names[i]) { p = static_cast<WeatherPreset>(i); return true; }
    return false;
}
Value weather_value(const ResolvedWeather& r) {
    return Value(Object{{"wind_speed", Value(static_cast<double>(r.wind_speed))}, {"wind_direction", Value(static_cast<double>(r.wind_direction))}, {"gustiness", Value(static_cast<double>(r.gustiness))},
                        {"cloud_coverage", Value(static_cast<double>(r.cloud_coverage))}, {"cloud_density", Value(static_cast<double>(r.cloud_density))}, {"cloud_type", Value(static_cast<double>(r.cloud_type))}, {"cloud_altitude", Value(static_cast<double>(r.cloud_altitude))},
                        {"cloud_spread", Value(static_cast<double>(r.cloud_spread))}, {"cloud_terrain", Value(static_cast<double>(r.cloud_terrain))}, {"cloud_peaks", Value(static_cast<double>(r.cloud_peaks))},
                        {"second_coverage", Value(static_cast<double>(r.second_coverage))}, {"second_altitude", Value(static_cast<double>(r.second_altitude))}, {"rain", Value(static_cast<double>(r.rain))}, {"rain_from_clouds", Value(static_cast<double>(r.rain_from_clouds))},
                        {"fog_density", Value(static_cast<double>(r.fog_density))}, {"cirrus", Value(static_cast<double>(r.cirrus))}, {"lighting", Value(static_cast<double>(r.lighting))}, {"blend", Value(static_cast<double>(r.blend))},
                        {"fog_layer_density", Value(static_cast<double>(r.fog_layer_density))}, {"fog_layer_height", Value(static_cast<double>(r.fog_layer_height))}, {"fog_layer_albedo", Value(static_cast<double>(r.fog_layer_albedo))},
                        {"sun_light_scale", Value(static_cast<double>(r.sun_light_scale))}, {"mist", Value(static_cast<double>(r.mist))}, {"mist_density", Value(static_cast<double>(r.mist_density))},
                        {"mist_height", Value(static_cast<double>(r.mist_height))}, {"mist_start", Value(static_cast<double>(r.mist_start))}, {"mist_gather", Value(static_cast<double>(r.mist_gather))},
                        {"mist_patches", Value(static_cast<double>(r.mist_patches))}, {"mist_patch_size", Value(static_cast<double>(r.mist_patch_size))}, {"mist_softness", Value(static_cast<double>(r.mist_softness))}});
}

RenderCommand g_render_command = nullptr;
LandCommand g_land_command = nullptr;

int cmd_weather(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage weather resolve [--preset p] [--target p] [--seconds s] [--at s] [--sun-light-scale s] [--place x,z] [--gust-size m] | rain [--preset p] [--cover c] [--rain r] [--type t] [--source clouds|everywhere] [--wind s] [--direction deg] [--seed n] [--at s] [--x m] [--y m] [--z m] | sky [--hour h] [--peak deg] [--latitude deg] [--day-of-year n] [--north-degrees deg] [--mirror-east] [--ev100 ev] [--fog d] [--rain r] [--fog-layer d] [--layer-height m] [--layer-albedo a] [--altitude m] [--turbidity t] [--rayleigh r] [--ozone o] [--aerosol-height m] [--aerosol-g g] [--aerosol-albedo a] [--aerosol-tint r,g,b] [--moon-phase p] [--moon-diameter deg] [--moon-disc s] [--moon-disc-white w] [--moon-sky s] | land <project> --world <name> [--at s] | probe | zones [--zones n] | fog-layer | capture --out dir [--hours 6,10,12,18,21] [--weather clear,overcast,rain,storm] [--width w --height h] [--tier layer|volumetric] [--zones n] [--fog-layer d] [--layer-height m] [--camera-height m,...] [--camera view|sun,...]\n"); return 2; }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "resolve") {
        Weather w;
        if (!preset_from(option(rest, "--preset", "clear"), w.preset) || !preset_from(option(rest, "--target", "clear"), w.target)) { std::printf("presets: clear, scattered, overcast, rain, storm, custom\n"); return 2; }
        const detail::NumericOptions numbers{rest};
        double at = 0;
        w.transition_seconds = 0;
        w.sun_light_scale = 1;
        if (!numbers.read("--seconds", w.transition_seconds) || !numbers.read("--sun-light-scale", w.sun_light_scale) ||
            !numbers.read("--at", at) || !numbers.read("--gust-size", w.gust_size)) return 2;
        double place[2] = {0, 0};
        const std::string_view where = numbers.value("--place", "");
        if (const auto comma = where.find(','); !where.empty() && (comma == std::string_view::npos || !detail::parse_number(where.substr(0, comma), place[0]) || !detail::parse_number(where.substr(comma + 1), place[1]))) {
            std::printf("--place takes x,z in metres\n");
            return 2;
        }
        w.sun_light_scale = std::clamp(w.sun_light_scale, 0.0f, 4.0f);
        const double ticks = std::max(0.0, at) * 30.0;
        if (ticks >= 0x1p64) { std::printf("--at exceeds the step range\n"); return 2; }
        const auto step = static_cast<std::uint64_t>(ticks);
        const ResolvedWeather r = resolve(w, step, 30);
        Value v = weather_value(r);
        v.as_object().push_back({"quantized_wind_speed", Value(static_cast<double>(resolve_quantized(w, step, 30).wind_speed))});
        v.as_object().push_back({"wind", vec(wind_at(r, at))});
        if (!where.empty()) {
            const float share = gust_share(gust_field(r, at, {}, wind_way(w, nullptr, at, 30)), place[0], place[1]);
            v.as_object().push_back({"gust_there", Value(static_cast<double>(share))});
            v.as_object().push_back({"wind_there", vec(wind_of(r, share))});
        }
        print(v);
        return 0;
    }
    if (sub == "rain") {
        Weather w;
        const std::string source = option(rest, "--source", "clouds");
        if (!preset_from(option(rest, "--preset", "custom"), w.preset)) { std::printf("presets: clear, scattered, overcast, rain, storm, custom\n"); return 2; }
        if (source != "clouds" && source != "everywhere") { std::printf("--source takes clouds or everywhere\n"); return 2; }
        w.rain_source = source == "clouds" ? RainSource::Clouds : RainSource::Everywhere;
        w.cloud_coverage = 0.45f;
        w.rain = 0.8f;
        w.cloud_type = 0.8f;
        double at = 0, x = 0, y = 0, z = 0;
        const detail::NumericOptions numbers{rest};
        if (!numbers.read("--cover", w.cloud_coverage) || !numbers.read("--rain", w.rain) || !numbers.read("--type", w.cloud_type) || !numbers.read("--wind", w.wind_speed) ||
            !numbers.read("--direction", w.wind_direction) || !numbers.read("--seed", w.seed) || !numbers.read("--at", at) || !numbers.read("--x", x) || !numbers.read("--y", y) ||
            !numbers.read("--z", z)) return 2;
        w.cloud_coverage = std::clamp(w.cloud_coverage, 0.0f, 1.0f);
        w.rain = std::clamp(w.rain, 0.0f, 1.0f);
        const ResolvedWeather r = preset_weather(w.preset, w);
        const WindWay way = wind_way(w, nullptr, at, 60);
        const CloudSky sky{r, {}, {-way.wind[0], -way.wind[1]}, {-way.air[0], -way.air[1]}};
        const auto here = [&](double px, double py, double pz) { return rain_here(sky, r, schema::Vec3d{px, py, pz}); };
        // 25 km of ground round the place, every 250 m
        int wet = 0;
        constexpr int kSide = 100;
        for (int i = 0; i < kSide * kSide; ++i) wet += here(x + 250.0 * (i % kSide - kSide / 2), 0, z + 250.0 * (i / kSide - kSide / 2)) > 0.05f ? 1 : 0;
        const float now = here(x, y, z);
        print(Value(Object{{"rain", Value(static_cast<double>(r.rain))}, {"everywhere", Value(static_cast<double>(rain_even(r)))}, {"here", Value(static_cast<double>(now))},
                           {"mm_per_hour_here", Value(kHeaviestRain * static_cast<double>(now))}, {"light_taken_per_km_here", Value(1.0 - std::exp(-1000.0 * rain_extinction(static_cast<double>(now))))},
                           {"share_of_ground", Value(static_cast<double>(wet) / (kSide * kSide))}, {"base_m", Value(static_cast<double>(rain_base(r)))},
                           {"cover_too_thin", Value(rain_wants_clouds(w, r))}}));
        return 0;
    }
    if (sub == "sky") {
        Sky sky;
        ResolvedWeather r;
        double hour = 12, moon_phase = static_cast<double>(sky.moon_phase);
        float altitude = 2;
        const detail::NumericOptions numbers{rest};
        const auto has = [&](std::string_view key) { return std::find(rest.begin(), rest.end(), key) != rest.end(); };
        sky.sun_by_location = has("--latitude");
        sky.mirror_east = has("--mirror-east");
        if (!numbers.read("--latitude", sky.latitude) || !numbers.read("--day-of-year", sky.day_of_year) ||
            !numbers.read("--north-degrees", sky.north_degrees)) return 2;
        if (!sky.sun_by_location && (sky.mirror_east || has("--day-of-year") || has("--north-degrees"))) {
            std::printf("supply --latitude for the sun at a real place\n");
            return 2;
        }
        if (sky.latitude < -90 || sky.latitude > 90 || sky.day_of_year < 1 || sky.day_of_year > 365 || std::abs(sky.north_degrees) > 360) {
            std::printf("--latitude takes -90 to 90, --day-of-year 1 to 365 and --north-degrees -360 to 360\n");
            return 2;
        }
        if (!numbers.read("--peak", sky.sun_peak_elevation) || !numbers.read("--ev100", sky.exposure_ev100) ||
            !numbers.read("--hour", hour) || !numbers.read("--turbidity", sky.turbidity) ||
            !numbers.read("--rayleigh", sky.rayleigh) || !numbers.read("--ozone", sky.ozone) ||
            !numbers.read("--aerosol-height", sky.aerosol_height) || !numbers.read("--aerosol-g", sky.aerosol_anisotropy) ||
            !numbers.read("--aerosol-albedo", sky.aerosol_albedo) || !numbers.read("--fog", r.fog_density) ||
            !numbers.read("--rain", r.rain) || !numbers.read("--fog-layer", r.fog_layer_density) ||
            !numbers.read("--layer-height", r.fog_layer_height) || !numbers.read("--layer-albedo", r.fog_layer_albedo) ||
            !numbers.read("--altitude", altitude) || !numbers.read("--moon-phase", moon_phase) ||
            !numbers.read("--moon-diameter", sky.moon_angular_diameter) || !numbers.read("--moon-disc", sky.moon_disc) ||
            !numbers.read("--moon-disc-white", sky.moon_disc_white) || !numbers.read("--moon-sky", sky.moon_sky)) return 2;
        altitude = std::max(0.0f, altitude);
        for (const char* name : {"--fog", "--rain", "--fog-layer"}) r.present = r.present || !numbers.value(name, "").empty();
        if (std::find(rest.begin(), rest.end(), "--aerosol-tint") != rest.end()) {
            const std::string_view tint = numbers.value("--aerosol-tint", "");
            const auto first = tint.find(','), last = tint.rfind(',');
            if (first == last || !detail::parse_number(tint.substr(0, first), sky.aerosol_tint.r) ||
                !detail::parse_number(tint.substr(first + 1, last - first - 1), sky.aerosol_tint.g) ||
                !detail::parse_number(tint.substr(last + 1), sky.aerosol_tint.b)) {
                std::printf("--aerosol-tint takes r,g,b\n");
                return 2;
            }
        }
        if (!(moon_phase >= 0.0 && moon_phase <= 1.0)) { std::printf("--moon-phase takes 0 to 1\n"); return 2; }
        sky.moon_phase = static_cast<float>(moon_phase);
        if (!(sky.moon_angular_diameter >= 0.0f && sky.moon_angular_diameter <= 20.0f)) { std::printf("--moon-diameter takes 0 to 20\n"); return 2; }
        if (!(sky.moon_disc >= 0.0f && sky.moon_disc <= 4.0f)) { std::printf("--moon-disc takes 0 to 4\n"); return 2; }
        if (!(sky.moon_disc_white >= 0.0f && sky.moon_disc_white <= 64.0f)) { std::printf("--moon-disc-white takes 0 to 64\n"); return 2; }
        if (!(sky.moon_sky >= 0.0f && sky.moon_sky <= 1.0f)) { std::printf("--moon-sky takes 0 to 1\n"); return 2; }
        const Atmosphere atm = atmosphere_of(sky, r);
        const AtmosphereTables t = build_tables(atm);
        const Vec3 sun = sun_direction(sky, hour);
        const Vec3 moon = moon_direction(sky, hour), tm = transmittance_towards(t, altitude, moon);
        const float phase = moon_phase_angle(sun, moon), moon_lux = sky.moon_illuminance * moon_brightness(phase);
        // what the sky and the haze show of the moon, and its disc as drawn: the light on the ground keeps all of it
        const float moon_shown = moon_lux * moon_sky_share(sky);
        const float disc_physical = moon_disc_luminance(std::max({tm.x, tm.y, tm.z}) * moon_lux, moon_angular_diameter(sky), moon_disc_peak(phase));
        const float disc_scale = moon_disc_scale(sky, disc_physical * 3.14159265f * display_scale(sky.exposure_ev100));
        // the sky's light by both bodies
        const auto both = [](Vec3 a, Vec3 b) { return Vec3{a.x + b.x, a.y + b.y, a.z + b.z}; };
        const Vec3 ts = transmittance_towards(t, altitude, sun), sky_e = both(sky_irradiance(t, altitude, sun, sky.sun_illuminance), sky_irradiance(t, altitude, moon, moon_lux));
        const double direct = static_cast<double>(luminance(ts) * sky.sun_illuminance * std::max(0.0f, sun.y)), diffuse = static_cast<double>(luminance(sky_e));
        const float peak = std::max(ts.x, std::max(ts.y, ts.z));
        const bool lit_sun = sun.y > 0.0f && peak > 1e-12f;
        const Vec3 light_color = lit_sun ? Vec3{ts.x / peak, ts.y / peak, ts.z / peak} : Vec3{1.0f, 1.0f, 1.0f};
        const double light_intensity = lit_sun ? static_cast<double>(peak) * static_cast<double>(sky.sun_illuminance) : 0.0;
        const Daylight day = daylight(sky);
        print(Value(Object{{"hour", Value(hour)}, {"daylight", Value(std::string(day.name()))}, {"sunrise", Value(day.sunrise)},
                           {"noon_height", Value(day.noon_height)}, {"sunset", Value(day.sunset)}, {"altitude", Value(static_cast<double>(altitude))}, {"sun", vec(sun)}, {"sun_transmittance", vec(ts)},
                           {"light_intensity", Value(light_intensity)}, {"light_color", vec(light_color)},
                           {"fog_layer_transmittance", Value(std::exp(-atm.fog_layer * fog_layer_column(atm, static_cast<double>(altitude), sun)))},
                           {"ground_illuminance_lux", Value(direct)}, {"sky_illuminance_lux", Value(diffuse)}, {"illuminance_lux", Value(direct + diffuse)},
                           {"zenith_luminance", vec(both(sky_luminance(t, altitude, {0, 1, 0}, sun, sky.sun_illuminance), sky_luminance(t, altitude, {0, 1, 0}, moon, moon_shown)))},
                           {"horizon_haze", vec(both(horizon_haze(t, altitude, sun, sky.sun_illuminance), horizon_haze(t, altitude, moon, moon_shown)))},
                           {"visibility_m", Value(visibility(atm, static_cast<double>(altitude)))}, {"display_scale", Value(static_cast<double>(display_scale(sky.exposure_ev100)))},
                           {"moon", vec(moon)}, {"moon_phase_angle_degrees", Value(static_cast<double>(phase) * 180.0 / 3.14159265358979323846)},
                           {"moon_illuminance_lux", Value(static_cast<double>(luminance(tm) * moon_lux * std::max(0.0f, moon.y)))}, {"moon_normal_illuminance_lux", Value(static_cast<double>(luminance(tm) * moon_lux))},
                           {"moon_angular_diameter_degrees", Value(static_cast<double>(moon_angular_diameter(sky)))}, {"moon_sky", Value(static_cast<double>(moon_sky_share(sky)))},
                           {"moon_disc_scale", Value(static_cast<double>(disc_scale))}, {"moon_disc_luminance", Value(static_cast<double>(disc_physical * disc_scale))}}));
        return 0;
    }
    if (sub == "probe") {
        const ProbeReport r = run_probe();
        print(Value(Object{{"hash", Value(hex(r.hash))}, {"noon_illuminance_lux", Value(static_cast<double>(r.noon_illuminance))}, {"zenith_luminance", Value(static_cast<double>(r.zenith_luminance))},
                           {"sunset_red_ratio", Value(static_cast<double>(r.sunset_red_ratio))}, {"tables_ms", Value(r.build_ms)}, {"sky_view_ms", Value(r.view_ms)}}));
        return 0;
    }
    if (sub == "zones") {
        int zones = 4;
        if (!detail::NumericOptions{rest}.read("--zones", zones)) return 2;
        const auto count = static_cast<std::uint32_t>(std::clamp(zones, 0, 256));
        const ZoneProbeReport r = run_zone_probe(count);
        print(Value(Object{{"hash", Value(hex(r.hash))}, {"zones", Value(static_cast<std::int64_t>(r.zones))}, {"points", Value(static_cast<std::int64_t>(r.points))}, {"inside", Value(r.inside)},
                           {"outside", Value(r.outside)}, {"monotonic", Value(r.monotonic)}, {"resolve_us", Value(r.resolve_us)}, {"zones_at_us", Value(r.zones_at_us)}, {"blend_ns_per_zone", Value(r.blend_ns_per_zone)}}));
        return r.hash != 0 && r.inside && r.outside && r.monotonic ? 0 : 1;
    }
    if (sub == "fog-layer") {
        const FogLayerReport r = run_fog_layer_probe();
        const auto f = [](float x) { return Value(static_cast<double>(x)); };
        print(Value(Object{{"hash", Value(hex(r.hash))}, {"visibility_m", Value(r.visibility_m)}, {"haze_visibility_m", Value(r.haze_visibility_m)}, {"column_error", Value(r.column_error)}, {"span_error", Value(r.span_error)},
                           {"clear_lux", f(r.clear_lux)}, {"layer_lux", f(r.layer_lux)}, {"haze_lux", f(r.haze_lux)}, {"layer_sun", f(r.layer_sun)}, {"haze_sun", f(r.haze_sun)},
                           {"above_sun", f(r.above_sun)}, {"above_zenith", f(r.above_zenith)}, {"above_sky", f(r.above_sky)},
                           {"clear_tables_ms", Value(r.clear_build_ms)}, {"layer_tables_ms", Value(r.layer_build_ms)}, {"layer_sky_view_ms", Value(r.layer_view_ms)}}));
        return r.hash != 0 ? 0 : 1;
    }
    if (sub == "land") {
        if (g_land_command != nullptr) return g_land_command(rest);
        std::printf("this build reads no world: jage::streaming is not linked\n");
        return 1;
    }
    if (sub == "capture" || sub == "cycle") {
        if (g_render_command != nullptr) return g_render_command(sub, rest);
        std::printf("this build draws no sky: jage::weather_render is not linked\n");
        return 1;
    }
    std::printf("unknown weather command %.*s\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// the weather and the sky are deterministic and physically plausible: two runs hash alike, noon is bright, sunset is red
bool probe_weather() {
    const ProbeReport a = run_probe(), b = run_probe();
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "weather", "two runs of the weather probe differ"); return false; }
    if (a.noon_illuminance < 60000 || a.noon_illuminance > 110000) { core::emit(core::Severity::Error, "weather", "noon illuminance outside 60000 to 110000 lux"); return false; }
    if (a.sunset_red_ratio < 2) { core::emit(core::Severity::Error, "weather", "the setting sun is not red"); return false; }
    return true;
}

// the fog layer hides at 1 km, keeps the day bright inside it and the sky and the sun above it as clear, and builds alike twice
bool probe_fog_layer() {
    const FogLayerReport r = run_fog_layer_probe();
    if (r.hash == 0) { core::emit(core::Severity::Error, "weather", "two builds of the fog layer's tables differ"); return false; }
    if (r.visibility_m < 900 || r.visibility_m > 1050) { core::emit(core::Severity::Error, "weather", "the fog layer of 0.0039 per m is not 1 km of visibility"); return false; }
    if (r.column_error > 1e-3) { core::emit(core::Severity::Error, "weather", "the fog layer's column is off its march by more than 0.1 percent"); return false; }
    if (r.span_error > 1e-3) { core::emit(core::Severity::Error, "weather", "the fog layer's span is off its march by more than 0.1 percent"); return false; }
    if (r.layer_lux < 0.75f * r.clear_lux) { core::emit(core::Severity::Error, "weather", "the fog layer takes more than a quarter of the clear day's light"); return false; }
    if (std::fabs(r.above_sun - 1) > 0.005f || std::fabs(r.above_zenith - 1) > 0.05f) { core::emit(core::Severity::Error, "weather", "the sun or the zenith above the fog layer is not the clear day's"); return false; }
    return true;
}

// a ridge under a fair sky: the map builds alike twice, the clouds come down to its summits, and a sky without the land's effect keeps its height
bool probe_clouds_land() {
    GroundHeights heights{-4096, -4096, 64, 129, 129, [](std::uint32_t z, std::span<float> out) {
        for (std::size_t x = 0; x < out.size(); ++x) {
            const float across = std::fabs(static_cast<float>(x) - 64.0f) / 40.0f, along = 0.75f + 0.25f * static_cast<float>(z % 32 < 16 ? z % 16 : 16 - z % 16) / 16.0f;
            out[x] = 1600.0f * std::max(0.0f, 1.0f - across) * along;
        }
    }, 1};
    const std::shared_ptr<const CloudGround> land = build_cloud_ground(heights), again = build_cloud_ground(heights);
    CloudGroundMap map = start_cloud_ground_map(land, 40, 16), twin = start_cloud_ground_map(again, 40, 16);
    fill_cloud_ground_map(map);
    fill_cloud_ground_map(twin);
    if (map.rgba != twin.rgba || map.hash != twin.hash) { core::emit(core::Severity::Error, "weather", "two builds of the land under the clouds differ"); return false; }
    CloudSky sky;
    sky.weather = resolve(Weather{}, 0, 30);
    sky.ground = &map;
    const CloudLandReport with = cloud_land_report(sky);
    if (!with.reaches()) { core::emit(core::Severity::Error, "weather", "the clouds do not come down to the summits: " + cloud_land_line(with)); return false; }
    sky.weather.cloud_terrain = 0;
    sky.weather.cloud_altitude = 3200;
    const CloudLandReport without = cloud_land_report(sky);
    if (without.reaches() || without.base_low != without.base_high) { core::emit(core::Severity::Error, "weather", "clouds without the land's effect do not keep their height"); return false; }
    return true;
}

}  // namespace

void register_render_command(RenderCommand command) noexcept { g_render_command = command; }
void register_land_command(LandCommand command) noexcept { g_land_command = command; }

}  // namespace jage::weather

JAGE_COMMAND("weather", "weather", "the weather and the sky: a resolved weather along a transition, the sky's photometric values and directional light_intensity and light_color at an hour, whether a world's clouds reach its mountains, the deterministic probe, the weather zones' probe and cost, the fog layer's probe, the sky and weather stills of the renderer on the boxes or the world stage with named views, paths, off-states and contact sheets, and a day cycle's frame times through the player's frame loop",
             "resolve [--preset p] [--target p] [--seconds s] [--at s] [--sun-light-scale s] [--place x,z] [--gust-size m] | rain [--preset p] [--cover c] [--rain r] [--type t] [--source clouds|everywhere] [--wind s] [--direction deg] [--seed n] [--at s] [--x m] [--y m] [--z m] | sky [--hour h] [--peak deg] [--latitude deg] [--day-of-year n] [--north-degrees deg] [--mirror-east] [--ev100 ev] [--fog d] [--rain r] [--fog-layer d] [--layer-height m] [--layer-albedo a] [--altitude m] [--turbidity t] [--rayleigh r] [--ozone o] [--aerosol-height m] [--aerosol-g g] [--aerosol-albedo a] [--aerosol-tint r,g,b] [--moon-phase p] [--moon-diameter deg] [--moon-disc s] [--moon-disc-white w] [--moon-sky s] | land <project> --world <name> [--at s] | probe | zones [--zones n] | fog-layer | capture --out dir [--stage boxes|world] [--seed n] [--camera stage|horizon|lookup-45|lookup-90|above-600|above-2600|above-3600|above-8000|forest|interior|sun|all,...] [--pitch deg] [--yaw deg] [--camera-height m,...] [--hours noon|low|night|h,...] [--weather clear|scattered|overcast|rain|storm,...] [--quality auto|low|medium|high,...] [--tier layer|volumetric|off] [--post on|off] [--exposure auto|ev] [--off clouds|fog|tier|night|milky-way|stars|shafts|detail|near|alto|cirrus|far-deck|cloud-shadows,...] [--moon-phase p] [--moon-diameter deg] [--moon-disc s] [--moon-disc-white w] [--moon-sky s] [--path move|fly|walk|tilt|stand] [--sequence n] [--motion] [--sheet] [--width w --height h] [--frames n] [--seconds s] [--zones n] [--fog-layer d] [--layer-height m] [--coverage c] [--cloud-altitude m] [--cloud-thickness m] | cycle [--stage boxes|world] [--quality auto|low|medium|high] [--hours h] [--speed s] [--fps f] [--width w --height h] [--transition-at h] [--transition-hours h] [--gpu-tables on|off] [--prefetch on|off] [--profile-over ms]", &jage::weather::cmd_weather, None,
             {.values = "preset target seconds at sun-light-scale place gust-size cover rain type source wind direction seed x y z hour peak latitude day-of-year north-degrees ev100 fog fog-layer "
                          "layer-height layer-albedo altitude turbidity rayleigh ozone aerosol-height aerosol-g aerosol-albedo aerosol-tint moon-phase moon-diameter "
                          "moon-disc moon-disc-white moon-sky world zones stage camera pitch yaw camera-height hours weather quality tier post exposure off path sequence "
                          "width height frames coverage cloud-altitude cloud-thickness speed fps transition-at transition-hours gpu-tables prefetch profile-over",
              .paths = "out",
              .flags = "motion sheet mirror-east"});
JAGE_TEST_SCENE_PROBE("sky", "weather", &jage::weather::probe_weather);
JAGE_TEST_SCENE_PROBE("weather_zones", "weather", &jage::weather::probe_zones);
JAGE_TEST_SCENE_PROBE("fog_layer", "weather", &jage::weather::probe_fog_layer);
JAGE_TEST_SCENE_PROBE("clouds_land", "weather", &jage::weather::probe_clouds_land);
