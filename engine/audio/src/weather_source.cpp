// The weather at the listener as audio parameters (manual 30): the values, the system `audio.weather` and the run `jage audio weather`.
#include <algorithm>
#include <cmath>

#include "director.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/regions.hpp"
#include "jage/weather/weather.hpp"

namespace jage::audio {

namespace {
std::int64_t g_source_ns = 0, g_source_cpu_ns = 0;  // the last frame's weather source (values and sets): wall and thread CPU time
struct WeatherSet { std::uint64_t world = 0; float gust = 0, rain = 0; };
WeatherSet g_set;  // the world the source wrote last, its gust and its rain: the next frame of that world limits from them

float limited(const Engine& e, const char* name, float to, float rate, double seconds) {
    const float last = e.parameter(e.find_parameter(name)), most = rate * static_cast<float>(std::max(seconds, 0.0));
    return std::clamp(to, last - most, last + most);
}

double step_seconds(std::uint64_t step, std::uint32_t base_hz) {
    sim::Clock clock;
    clock.base_hz = std::max<std::uint32_t>(1, base_hz);
    return static_cast<double>(clock.elapsed_ns(step)) / static_cast<double>(sim::kNanosecondsPerSecond);
}

// once a frame in the world whose listener the engine hears: its weather, reached by the mixer over the frame's seconds
void present(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds) {
    Engine& e = engine();
    if (!e.running()) return;
    soundscape_clock(world, step, base_hz);  // each world's own water and sky
    if (listener_world() != &world) return;
    JAGE_PROFILE_ZONE("audio.weather", "audio");
    const std::int64_t t0 = platform::monotonic_ns(), c0 = platform::thread_cpu_ns();
    Vec3 at{};
    (void)world_listener(world, at);
    water::prefetch_sea_point(world, step, base_hz, at);
    WeatherValues v = weather_values(world, step, base_hz, at);
    // a world's first frame, or a value another set (a reset's default, a game's), takes the weather at once as the other parameters
    if (v.weather) {
        const bool same = g_set.world == world.id();
        if (same && e.parameter(e.find_parameter(kWeatherGust)) == g_set.gust) v.gust = limit_gust(e, v.gust, seconds);
        if (same && e.parameter(e.find_parameter(kWeatherRain)) == g_set.rain) v.rain = limit_rain(e, v.rain, seconds);
        g_set = {world.id(), v.gust, v.rain};
    }
    apply_weather_values(e, v, seconds);
    g_source_ns = platform::monotonic_ns() - t0;
    g_source_cpu_ns = platform::thread_cpu_ns() - c0;
}

std::shared_ptr<void> attach(sim::Simulation& simulation) {
    sim::System s = sim::declared("audio.weather");
    s.user = &simulation;
    s.main = [](ecs::World& w, const sim::Tick& tick, void* user) {
        const auto* simulation = static_cast<sim::Simulation*>(user);
        present(w, tick.step, simulation->clock().base_hz, tick.dt);
    };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "audio", "audio.weather: " + error); return nullptr; }
    return std::shared_ptr<void>(new int(0), [](int* p) { delete p; });
}

void hash_value(std::uint64_t& h, float v) { h = core::xxh64(&v, sizeof v, h); }
}  // namespace

void link_weather_source() noexcept {}

WeatherValues weather_values(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position) {
    WeatherValues v;
    if (weather::find_weather(world) != nullptr) {
        const weather::ResolvedWeather r = weather::resolve(world, step, base_hz, position);
        // the ear hears the gust come over the place about it, not over one blade
        const weather::WindSample wind = weather::wind_sample(world, step, base_hz, position, {1.5f, 0.9f});
        v.weather = true;
        v.rain = r.rain;
        v.fog = weather::fog_extinction_at(r, position.y);
        v.wind = wind.speed;
        v.gust = wind.gust;
    }
    const water::SeaPoint sea = water::sea_point(world, step, base_hz, position);
    if (sea.present) {
        v.sea = true;
        v.wave_height = sea.significant_wave_height;
        v.surface = sea.dry ? std::fabs(position.y - sea.surface) : position.y - sea.surface;  // a dry room below the sea is not under water
        v.breaking = sea.whitecaps;
    }
    return v;
}

float limit_gust(const Engine& e, float gust, double seconds) { return limited(e, kWeatherGust, gust, kGustRate, seconds); }
float limit_rain(const Engine& e, float rain, double seconds) { return limited(e, kWeatherRain, rain, kRainRate, seconds); }

void apply_weather_values(Engine& e, const WeatherValues& v, double seconds) {
    if (v.weather) {
        (void)e.set_parameter(kWeatherRain, v.rain, seconds);
        (void)e.set_parameter(kWeatherWind, v.wind, seconds);
        (void)e.set_parameter(kWeatherGust, v.gust, seconds);
        (void)e.set_parameter(kWeatherFog, v.fog, seconds);
    }
    if (v.sea) {
        (void)e.set_parameter(kSeaWaveHeight, v.wave_height, seconds);
        (void)e.set_parameter(kSeaSurface, v.surface, seconds);
        (void)e.set_parameter(kSeaBreaking, v.breaking, seconds);
    }
}

WeatherRunReport run_weather_audio(const WeatherRunDesc& d) {
    WeatherRunReport rep;
    if (d.workers > 0) {
        if (jobs::started()) jobs::stop();
        jobs::start(d.workers);
    }
    rep.workers = jobs::started() ? jobs::worker_count() : 1;
    Engine& e = engine();
    if (!e.running() || e.device_info().backend != "offline") {
        EngineDesc ed;
        ed.device = "offline";
        std::string error;
        if (!e.start(ed, error)) { core::emit(core::Severity::Error, "audio", "the offline engine: " + error); return rep; }
    }
    e.reset();
    const std::uint32_t hz = std::max<std::uint32_t>(1, d.hz);
    scene::link_builtin_components();
    weather::link_weather_components();
    water::link_water_components();
    link_components();
    {
        ecs::World world;
        const ecs::Entity we = world.create<weather::Weather>();
        weather::Weather& w = *world.get<weather::Weather>(we);
        w.preset = static_cast<weather::WeatherPreset>(std::min<std::uint32_t>(d.from, 5));
        w.target = static_cast<weather::WeatherPreset>(std::min<std::uint32_t>(d.to, 5));
        w.transition_start = hz;
        w.transition_seconds = static_cast<float>(d.seconds);
        w.seed = d.seed;
        if (d.gustiness >= 0) {
            w.preset = w.target = weather::WeatherPreset::Custom;
            w.wind_speed = 12;
            w.gustiness = std::min(d.gustiness, 1.0f);
            w.transition_seconds = 0;
        }
        (void)world.create<scene::Transform, water::Ocean>();
        const ecs::Entity ears = world.create<scene::Transform, AudioListener>();
        world.get<scene::Transform>(ears)->position = d.listener;
        if (d.zone) {
            // a box whose surface lies 10 m beyond the listener along -x: the listener in its 50 m blend, the zone's own transition
            const ecs::Entity z = world.create<scene::Transform, weather::WeatherZone>();
            world.get<scene::Transform>(z)->position = {d.listener.x + 190, 0, d.listener.z};
            weather::WeatherZone& zone = *world.get<weather::WeatherZone>(z);
            zone.size = {400, 200, 400};
            zone.blend = 50;
            zone.preset = weather::WeatherPreset::Custom;
            zone.wind_speed = 14;
            zone.target = weather::WeatherPreset::Storm;
            zone.transition_start = hz + static_cast<std::uint64_t>(d.seconds * 0.25 * hz);
            zone.transition_seconds = static_cast<float>(d.seconds * 0.5);
        }
        sim::Simulation simulation(world, hz);
        attach_world(world);
        if (d.rain_layer) {
            // a tone of two periods a 256-frame block, so each block's RMS is its gain's
            assets::AudioClip pcm;
            pcm.sample_rate = 48000;
            pcm.channels = 1;
            pcm.samples.resize(48000);
            for (std::size_t i = 0; i < pcm.samples.size(); ++i) pcm.samples[i] = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 375.0 * static_cast<double>(i) / 48000.0));
            std::string error;
            SoundGroupDesc g;
            g.id = "weather.rain-layer";
            g.params.loop = true;
            g.params.spatial = SpatialMode::TwoD;
            g.variations.push_back(Variation{make_clip(pcm, ClipFormat::Float32, "rain layer", error)});
            g.volume_curve.parameter = kWeatherRain;
            g.volume_curve.points = {{0, 0}, {1, 1}};
            (void)e.play(e.define_group(g));
        }
        std::string error;
        if (!d.capture.empty() && !e.start_capture(d.capture, error)) core::emit(core::Severity::Warning, "audio", "capture: " + error);
        const std::uint64_t frames = static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round((d.seconds + 2.0) * hz)));
        const std::int64_t frame_ns = static_cast<std::int64_t>(1'000'000'000 / hz);
        std::vector<std::int64_t> cost;
        std::uint64_t stalls = 0;
        float raw_before = 0;
        double deviation2 = 0;
        std::uint32_t measured = 0;
        const std::uint64_t builds = water::sampler_builds();
        const std::int64_t started = platform::monotonic_ns();
        const double towards = static_cast<double>(world.get<weather::Weather>(we)->wind_direction) * (3.14159265358979323846 / 180.0);
        for (std::uint64_t f = 0; f < frames; ++f) {
            Vec3 at = d.listener;
            if (d.drive != 0) {
                const double way = d.drive * step_seconds(simulation.step() + 1, hz);
                at.x -= static_cast<float>(std::sin(towards) * way);
                at.z -= static_cast<float>(std::cos(towards) * way);
                world.get<scene::Transform>(ears)->position = at;
            }
            (void)simulation.run(1);
            g_source_ns = g_source_cpu_ns = 0;
            const std::uint64_t stalls_before = water::sampler_stalls();
            simulation.present(frame_ns);
            cost.push_back(g_source_ns);
            if (f > 0) {
                stalls += water::sampler_stalls() - stalls_before;
                rep.source_cpu_us_max = std::max(rep.source_cpu_us_max, static_cast<double>(g_source_cpu_ns) / 1000.0);
            }
            // the gust's limit against the envelope's own path, past the first frames' ramp from the parameter's default
            const double now = step_seconds(simulation.step(), hz);
            const float raw = weather_values(world, simulation.step(), hz, at).gust;
            const float target = e.parameter(e.find_parameter(kWeatherGust));
            if (now >= 2.0) {
                const float rate = std::fabs(raw - raw_before) * static_cast<float>(hz);
                rep.gust_raw_rate = std::max(rep.gust_raw_rate, rate);
                if (rate > kGustRate) ++rep.gust_limited;
                rep.gust_max_deviation = std::max(rep.gust_max_deviation, std::fabs(target - raw));
                deviation2 += static_cast<double>(target - raw) * static_cast<double>(target - raw);
                ++measured;
            }
            raw_before = raw;
            WeatherValues v;
            v.weather = v.sea = true;
            v.rain = e.parameter(e.find_parameter(kWeatherRain));
            v.wind = e.parameter(e.find_parameter(kWeatherWind));
            v.gust = e.parameter(e.find_parameter(kWeatherGust));
            v.fog = e.parameter(e.find_parameter(kWeatherFog));
            v.wave_height = e.parameter(e.find_parameter(kSeaWaveHeight));
            v.surface = e.parameter(e.find_parameter(kSeaSurface));
            v.breaking = e.parameter(e.find_parameter(kSeaBreaking));
            rep.frame_values.push_back(v);
            rep.frame_steps.push_back(simulation.step());
            host_frame(1.0 / hz);
            // the first frame takes the parameters from their defaults to the weather: the trace starts after it
            if (f == 0) e.trace_parameters(true);
            if (d.pace > 0) {
                const std::int64_t due = started + static_cast<std::int64_t>(static_cast<double>((f + 1) * static_cast<std::uint64_t>(frame_ns)) / d.pace);
                if (const std::int64_t wall = platform::monotonic_ns(); due > wall) platform::sleep_ns(due - wall);
            }
        }
        e.trace_parameters(false);
        rep.blocks_trace = e.take_parameter_trace();
        if (!d.capture.empty()) e.stop_capture();
        detach_world(world);
        rep.frames = static_cast<std::uint32_t>(frames);
        rep.sampler_stalls = stalls;
        rep.sampler_builds = water::sampler_builds() - builds;
        rep.wall_seconds = static_cast<double>(platform::monotonic_ns() - started) / 1e9;
        if (!cost.empty()) rep.source_us_first = static_cast<double>(cost.front()) / 1000.0;
        for (std::size_t i = 1; i < cost.size(); ++i) rep.source_us_max_after = std::max(rep.source_us_max_after, static_cast<double>(cost[i]) / 1000.0);
        if (measured > 0) rep.gust_rms_deviation = static_cast<float>(std::sqrt(deviation2 / static_cast<double>(measured)));
        if (!cost.empty()) {
            std::vector<std::int64_t> sorted = cost;
            std::sort(sorted.begin(), sorted.end());
            rep.source_us_median = static_cast<double>(sorted[sorted.size() / 2]) / 1000.0;
            rep.source_us_max = static_cast<double>(sorted.back()) / 1000.0;
            rep.slow_frames = static_cast<std::uint32_t>(std::count_if(cost.begin(), cost.end(), [](std::int64_t ns) { return ns > 2'000'000; }));
        }
    }
    e.reset();
    rep.blocks = static_cast<std::uint32_t>(rep.blocks_trace.size());
    // per weather parameter: its range, its path and the largest change between two consecutive blocks
    std::uint64_t h = 0x5EA;
    for (const ParameterDesc& p : weather_parameters()) {
        WeatherRunTrack t;
        t.name = p.name;
        t.min = p.min;
        t.max = p.max;
        const ParamId id = e.find_parameter(p.name);
        if (id == kNoParameter || rep.blocks_trace.empty()) { rep.tracks.push_back(t); continue; }
        t.first = t.lowest = t.highest = rep.blocks_trace.front().values[id];
        for (std::size_t b = 0; b < rep.blocks_trace.size(); ++b) {
            const float v = rep.blocks_trace[b].values[id];
            hash_value(h, v);
            t.lowest = std::min(t.lowest, v);
            t.highest = std::max(t.highest, v);
            t.last = v;
            if (b == 0) continue;
            const float step = std::fabs(v - rep.blocks_trace[b - 1].values[id]);
            if (step > t.max_step) {
                t.max_step = step;
                t.max_step_at = static_cast<double>(rep.blocks_trace[b].frame) / static_cast<double>(std::max<std::uint32_t>(1, e.impl().rate));
                t.max_step_frames = rep.blocks_trace[b].frames;
            }
        }
        rep.tracks.push_back(t);
    }
    for (const WeatherValues& v : rep.frame_values) for (float x : {v.rain, v.wind, v.gust, v.fog, v.wave_height, v.surface, v.breaking}) hash_value(h, x);
    rep.hash = h;
    // the rain layer: each full block's RMS against the full block before it (a frame's short last block holds part of a period)
    const std::uint32_t full = e.desc().period_frames;
    const Engine::ParameterBlock* before = nullptr;
    for (const Engine::ParameterBlock& b : rep.blocks_trace) {
        if (b.frames != full) continue;
        if (before == nullptr) rep.rms_first = b.rms;
        rep.rms_last = b.rms;
        if (before != nullptr && before->rms > 1e-4f) {
            const float drop = (before->rms - b.rms) / before->rms;
            rep.rms_worst_drop = std::max(rep.rms_worst_drop, drop);
            if (drop > 0.01f) ++rep.dropouts;
        }
        before = &b;
    }
    return rep;
}

}  // namespace jage::audio

JAGE_SYSTEM("audio.weather", "audio") {
    s.group(jage::schema::SystemGroup::Presentation)
        .reads<jage::audio::AudioListener, jage::scene::LocalToWorld, jage::weather::Weather, jage::weather::WeatherZone, jage::water::Ocean>()
        .reads<jage::scene::Transform, jage::water::WaterExcluder, jage::weather::EnvironmentRegion, jage::spline::Spline>()
        .doc("the weather at an attached world's listener as the audio parameters weather.* and sea.*, reached by the mixer over the frame (manual 30)");
}

static const jage::schema::Registration jage_audio_weather_registration{[] { jage::sim::register_world_systems(&jage::audio::attach); }};
