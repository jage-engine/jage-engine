// Audio parameters and the weather at the listener (manual chapter 30, "Parameters" and "Weather parameters"): one test per line.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"
#include "jage/weather/regions.hpp"

namespace a = jage::audio;
namespace p = jage::platform;
namespace json = jage::core::json;

namespace {

a::Engine& offline() {
    a::Engine& e = a::engine();
    if (!e.running() || e.device_info().backend != "offline") {
        a::EngineDesc d;
        d.device = "offline";
        std::string error;
        JAGE_CHECK(e.start(d, error));
    }
    e.reset();
    return e;
}

// a tone of two periods a 256-frame block (375 Hz at 48 kHz): any 256 frames of it hold whole periods, so a window's RMS is its gain's
a::ClipRef tone(float amplitude = 0.5f, double seconds = 1.0, double hz = 375.0) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(static_cast<std::size_t>(seconds * 48000));
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = amplitude * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * hz * static_cast<double>(i) / 48000.0));
    std::string error;
    return a::make_clip(c, a::ClipFormat::Float32, "tone", error);
}

a::SoundGroupDesc looping(const std::string& id, const a::ClipRef& clip) {
    a::SoundGroupDesc g;
    g.id = id;
    g.params.loop = true;
    g.params.spatial = a::SpatialMode::TwoD;
    g.variations.push_back(a::Variation{clip});
    return g;
}

// The per-block RMS helper: the master output's RMS over each consecutive window of `window` frames, every channel.
std::vector<double> window_rms(const jage::assets::AudioClip& clip, std::size_t window) {
    std::vector<double> out;
    const std::size_t ch = std::max<std::size_t>(1, clip.channels);
    for (std::size_t f = 0; f + window <= clip.frames(); f += window) {
        double sum = 0;
        for (std::size_t i = f * ch; i < (f + window) * ch; ++i) sum += static_cast<double>(clip.samples[i]) * static_cast<double>(clip.samples[i]);
        out.push_back(std::sqrt(sum / static_cast<double>(window * ch)));
    }
    return out;
}

bool read_capture(const std::string& path, jage::assets::AudioClip& out) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    return p::read_file(path, bytes) && jage::assets::decode_wav(bytes, out, error);
}

json::Value doc(std::string_view text) {
    json::Value v;
    json::ParseError error;
    JAGE_CHECK(json::parse(text, v, error));
    return v;
}

const a::WeatherRunTrack& track(const a::WeatherRunReport& r, std::string_view name) {
    static const a::WeatherRunTrack none;
    for (const a::WeatherRunTrack& t : r.tracks) if (t.name == name) return t;
    return none;
}

}  // namespace

// Bug: a voice on a bus defined in its frame started before the bus reached the mixer, so it played on the master for its whole life
JAGE_TEST(mixer, a_voice_on_a_bus_defined_in_its_frame_plays_through_the_bus) {
    a::Engine& e = offline();
    a::BusDesc half;
    half.id = "half";
    half.volume = 0.5f;
    (void)e.define_bus(half);
    a::SoundGroupDesc g = looping("tone", tone());
    g.params.bus = "half";
    (void)e.play(e.define_group(g));
    e.trace_parameters(true);
    e.frame(0.05);
    e.trace_parameters(false);
    float rms = 0;
    for (const a::Engine::ParameterBlock& b : e.take_parameter_trace()) if (b.frames == 256) rms = b.rms;
    std::printf("a tone on a half-volume bus defined in its frame: RMS %.5f\n", static_cast<double>(rms));
    JAGE_CHECK(std::fabs(rms - 0.5f * 0.35355f) < 0.001f);
}

JAGE_TEST(parameters, the_registry_holds_the_weathers_and_up_to_64) {
    a::Engine& e = offline();
    const std::vector<a::ParameterState> start = e.parameters();
    JAGE_CHECK(start.size() == a::weather_parameters().size() && start.size() == 7);
    for (const a::ParameterState& s : start) JAGE_CHECK(s.weather && s.value == s.default_value);
    // a weather parameter keeps the engine's range
    const a::ParamId rain = e.define_parameter(a::ParameterDesc{a::kWeatherRain, -5, 5, 2});
    JAGE_CHECK(rain == e.find_parameter(a::kWeatherRain) && e.parameters()[rain].min == 0 && e.parameters()[rain].max == 1);
    // game parameters up to 64, then refused
    std::uint32_t defined = 0;
    for (std::uint32_t i = 0; i < 70; ++i)
        if (e.define_parameter(a::ParameterDesc{"game.p" + std::to_string(i), 0, 10, 5}) != a::kNoParameter) ++defined;
    JAGE_CHECK(defined == 64 - 7 && e.parameters().size() == 64);
    // a set clamps into the range, NaN is refused, an unknown name is refused
    const a::ParamId g = e.find_parameter("game.p0");
    JAGE_CHECK(e.set_parameter(g, 40) && e.parameter(g) == 10.0f);
    JAGE_CHECK(!e.set_parameter(g, std::nanf("")) && e.parameter(g) == 10.0f);
    JAGE_CHECK(!e.set_parameter("game.none", 1));
    // a redefinition clamps the value into the new range
    JAGE_CHECK(e.define_parameter(a::ParameterDesc{"game.p0", 0, 4, 1}) == g && e.parameter(g) == 4.0f);
    // reset drops the game's parameters and brings the weather's back at their defaults
    (void)e.set_parameter(a::kSeaSurface, 3);
    e.reset();
    JAGE_CHECK(e.parameters().size() == 7 && e.find_parameter("game.p0") == a::kNoParameter && e.parameter(e.find_parameter(a::kSeaSurface)) == 50.0f);
}

// Bug: a snapshot with a weight curve that a game also transitioned to applied twice (-24 dB for its -12)
JAGE_TEST(parameters, a_weighted_snapshot_refuses_a_transition) {
    a::Engine& e = offline();
    const a::ParamId storm = e.define_parameter(a::ParameterDesc{"game.storm", 0, 1, 0});
    a::BusDesc fx;
    fx.id = "fx";
    (void)e.define_bus(fx);
    a::Snapshot s;
    s.name = "storm";
    s.buses.push_back(a::SnapshotBus{"fx", -12, 0, 0, {}});
    s.weight = a::ParameterCurve{"game.storm", {{0, 0}, {1, 1}}};
    e.define_snapshot(s);
    (void)e.set_parameter(storm, 1);
    e.frame(0.02);
    JAGE_CHECK(!e.transition_to("storm", 0) && !e.transition_to("storm", 0.5f));
    e.frame(1.0);
    const auto db = [&] { for (const a::BusState& b : e.buses()) if (b.id == "fx") return b.snapshot_db; return 1.0f; };
    JAGE_CHECK(db() == -12.0f);
}

namespace {
// the full blocks of the next two frames of `dt` whose master RMS lies between two levels (each kept 0.002 clear)
std::uint32_t blocks_between(a::Engine& e, double dt, float from, float to) {
    e.trace_parameters(true);
    e.frame(dt);
    e.frame(dt);
    e.trace_parameters(false);
    const float lo = std::min(from, to) + 0.002f, hi = std::max(from, to) - 0.002f;
    std::uint32_t n = 0;
    for (const a::Engine::ParameterBlock& b : e.take_parameter_trace()) if (b.frames == 256 && b.rms > lo && b.rms < hi) ++n;
    return n;
}
}  // namespace

// Bug: every bus change ramped over its frame, so after a 0.3 s hitch a user volume or a mute took 0.3 s; only the snapshots ramp, over at most 50 ms
JAGE_TEST(mixer, after_a_long_frame_only_the_snapshots_ramp_and_over_50_ms) {
    a::Engine& e = offline();
    const a::ParamId storm = e.define_parameter(a::ParameterDesc{"game.storm", 0, 1, 0});
    a::BusDesc fx;
    fx.id = "fx";
    const a::BusId bus = e.define_bus(fx);
    a::Snapshot weighted;
    weighted.name = "storm";
    weighted.buses.push_back(a::SnapshotBus{"fx", -12, 0, 0, {}});
    weighted.weight = a::ParameterCurve{"game.storm", {{0, 0}, {1, 1}}};
    e.define_snapshot(weighted);
    a::Snapshot quiet;
    quiet.name = "quiet";
    quiet.buses.push_back(a::SnapshotBus{"fx", -6, 0, 0, {}});
    e.define_snapshot(quiet);
    a::SoundGroupDesc g = looping("tone", tone());
    g.params.bus = "fx";
    (void)e.play(e.define_group(g));
    e.frame(0.3);
    e.frame(0.3);
    const float full = 0.35355f, half = 0.5f * full, quieter = half * 0.50119f, low = half * 0.25119f;
    e.set_user_volume("fx", 0.5f);
    const std::uint32_t user = blocks_between(e, 0.3, full, half);
    e.set_bus_mute(bus, true);
    const std::uint32_t muted = blocks_between(e, 0.3, half, 0);
    e.set_bus_mute(bus, false);
    e.frame(0.3);
    e.frame(0.3);
    JAGE_CHECK(e.transition_to("quiet", 0));
    const std::uint32_t jump = blocks_between(e, 0.3, half, quieter);
    // the layer at its full weight pulls the bus from quiet's -6 dB to its -12 dB
    (void)e.set_parameter(storm, 1);
    const std::uint32_t layer = blocks_between(e, 0.3, quieter, low);
    std::printf("blocks between the levels after 0.3 s frames: user volume %u, mute %u, weighted snapshot %u, transition of 0 s %u\n", user, muted, layer, jump);
    JAGE_CHECK(user <= 2 && muted <= 2 && jump <= 2);
    JAGE_CHECK(layer >= 8 && layer <= 11);
}

// Bug: a restarted engine kept its buses' state, so a bus's first gain on the new mixer ramped from the mixer's 1 over the last frame
JAGE_TEST(mixer, a_restarted_engine_lands_every_bus_within_a_block) {
    a::Engine& e = offline();
    a::BusDesc half;
    half.id = "half";
    half.volume = 0.5f;
    (void)e.define_bus(half);
    e.frame(0.3);
    e.frame(0.3);
    e.stop();
    a::EngineDesc d;
    d.device = "offline";
    std::string error;
    JAGE_CHECK(e.start(d, error));
    a::SoundGroupDesc g = looping("tone", tone());
    g.params.bus = "half";
    (void)e.play(e.define_group(g));
    e.trace_parameters(true);
    e.frame(0.1);
    e.frame(0.1);
    e.trace_parameters(false);
    std::uint32_t loud = 0, full = 0;
    for (const a::Engine::ParameterBlock& b : e.take_parameter_trace()) {
        if (b.frames != 256 || b.rms < 0.01f) continue;
        ++full;
        if (b.rms > 0.5f * 0.35355f + 0.002f) ++loud;
    }
    std::printf("a restarted engine: %u full blocks, %u louder than the half-volume bus\n", full, loud);
    // the bus's first gain on a new mixer is taken at once, as after its definition: no block above the bus's level
    JAGE_CHECK(full > 20 && loud == 0);
}

// Rule (manual 30, "Parameters"): a voice whose volume curve falls to 0 gives up its mixer voice only when the mixer's value is there.
JAGE_TEST(parameters, a_volume_curve_at_0_releases_the_voice_only_when_the_mixer_is_at_0) {
    a::Engine& e = offline();
    const a::ParamId level = e.define_parameter(a::ParameterDesc{"game.level", 0, 1, 1});
    a::SoundGroupDesc g = looping("level", tone());
    g.volume_curve = a::ParameterCurve{"game.level", {{0, 0}, {1, 1}}};
    const a::VoiceHandle v = e.play(e.define_group(g));
    e.frame(0.05);
    (void)e.set_parameter(level, 0, 1.0);
    bool real_while_audible = true;
    double released_at = -1, reached_at = -1, t = 0;
    for (int i = 0; i < 30; ++i) {
        e.frame(0.05);
        t += 0.05;
        if (reached_at < 0 && e.parameter_state(level).mixer == 0) reached_at = t;
        if (reached_at < 0) real_while_audible = real_while_audible && e.voice(v).real;
        if (released_at < 0 && !e.voice(v).real) released_at = t;
    }
    std::printf("the curve's parameter set to 0 over 1 s: the mixer there at %.2f s, the voice released at %.2f s\n", reached_at, released_at);
    JAGE_CHECK(real_while_audible && reached_at > 0.9 && released_at >= reached_at + 0.09 && released_at <= reached_at + 0.2);
    JAGE_CHECK(e.active(v) && e.voice(v).virtualized);
}

// Bug: a pitch curve at 0 played a real voice at 1/64 speed while a virtual one's clock stood still
JAGE_TEST(mixer, a_pitch_curve_at_zero_moves_a_voice_at_a_64th_real_or_virtual) {
    a::Engine& e = offline();
    (void)e.define_parameter(a::ParameterDesc{"game.speed", 0, 1, 0});
    a::SoundGroupDesc g = looping("engine", tone(0.5f, 10.0));
    g.pitch_curve = a::ParameterCurve{"game.speed", {{0, 0}, {1, 1}}};
    g.params.priority = 200;
    a::SoundGroupDesc decoy = looping("decoy", tone());
    decoy.params.priority = 0;  // with one real voice the decoy keeps it
    (void)e.play(e.define_group(decoy));
    const a::VoiceHandle v = e.play(e.define_group(g));
    e.frame(0.1);
    double before = e.voice(v).time;
    bool ok = true;
    for (const int real : {1, 64, 1}) {
        e.set_real_voices(real);
        for (int i = 0; i < 32; ++i) e.frame(0.1);
        // 3.2 s at a 64th: 0.05 s of the clip, a frame's 1.6 ms either side where the voice changes hands
        const double moved = e.voice(v).time - before;
        std::printf("real voices %d: the voice is %s, moved %.5f s into its clip\n", real, e.voice(v).real ? "real" : "virtual", moved);
        ok &= e.voice(v).real == (real > 1) && std::fabs(moved - 0.05) < 0.0035;
        before = e.voice(v).time;
    }
    JAGE_CHECK(ok);
}

JAGE_TEST(parameters, curves_round_trip_through_the_documents) {
    a::Engine& e = offline();
    std::string error;
    const json::Value group = doc(R"({"id":"engine","variations":[],"loop":true,"volume_curve":{"parameter":"game.speed","points":[[0,0],[0.5,0.8],[1,1]]},"pitch_curve":{"parameter":"weather.wind","points":[[0,1],[30,1.5]]}})");
    a::SoundGroupDesc g;
    JAGE_CHECK(a::group_from_json(group, "", a::ClipPolicy{}, g, error));
    JAGE_CHECK(g.volume_curve.parameter == "game.speed" && g.volume_curve.points.size() == 3 && g.volume_curve.points[1].y == 0.8f);
    JAGE_CHECK(g.pitch_curve.parameter == "weather.wind" && g.pitch_curve.evaluate(15) == 1.25f && g.pitch_curve.evaluate(90) == 1.5f);
    a::SoundGroupDesc again;
    JAGE_CHECK(a::group_from_json(a::group_to_json(g), "", a::ClipPolicy{}, again, error));
    JAGE_CHECK(json::write_line(a::group_to_json(again)) == json::write_line(a::group_to_json(g)));
    // a group's curve defines its parameter over the curve's x range when nothing has
    (void)e.define_group(g);
    const a::ParamId speed = e.find_parameter("game.speed");
    JAGE_CHECK(speed != a::kNoParameter && e.parameters()[speed].min == 0 && e.parameters()[speed].max == 1);
    const json::Value mixer = doc(R"({"buses":[{"id":"fx"}],"snapshots":[{"name":"storm","buses":[{"bus":"fx","volume_db":-12}],"weight_curve":{"parameter":"weather.rain","points":[[0.25,0],[1,1]]}}]})");
    JAGE_CHECK(e.load_mixer(mixer, error));
    const std::string written = json::write_line(e.mixer_json());
    std::printf("mixer document: %s", written.c_str());
    JAGE_CHECK(written.find(R"("weight_curve":{"parameter":"weather.rain","points":[[0.25,0.0],[1.0,1.0]]})") != std::string::npos);
    // refused: unsorted, more than 8 points, a point that is not [x, y], no parameter
    a::ParameterCurve c;
    JAGE_CHECK(!a::curve_from_json(doc(R"({"parameter":"x","points":[[1,0],[0,1]]})"), c, error) && error.find("order") != std::string::npos);
    JAGE_CHECK(!a::curve_from_json(doc(R"({"parameter":"x","points":[[0,0],[1,0],[2,0],[3,0],[4,0],[5,0],[6,0],[7,0],[8,0]]})"), c, error) && error.find("more than 8") != std::string::npos);
    JAGE_CHECK(!a::curve_from_json(doc(R"({"parameter":"x","points":[[0,0,1]]})"), c, error) && error.find("[x, y]") != std::string::npos);
    JAGE_CHECK(!a::curve_from_json(doc(R"({"points":[[0,0]]})"), c, error) && error.find("no parameter") != std::string::npos);
}

// Acceptance: Clear to Storm with a zone and no Buoyant body builds every sea ahead on a job, no frame's source over 2 ms of CPU (runs first)
JAGE_TEST(weather, a_transition_builds_its_seas_ahead_and_no_frame_waits_for_one) {
    a::WeatherRunDesc d;
    d.zone = true;
    d.rain_layer = false;
    d.workers = 4;
    d.pace = 4;  // a zone stair's 1.25 s lead is 0.31 s of wall time for a build of a median 10.8 ms, 123 ms at most under a load of 18
    // the stall count and the CPU bound depend on the machine keeping pace: a miss runs the whole transition again
    jage::test::timing_holds("audio.weather sampler stalls and source CPU", "no stall after the first frame, no frame's source over 2000 us of CPU", [&] {
        const a::WeatherRunReport r = a::run_weather_audio(d);
        std::printf("samplers built %llu, stalls after the first frame %llu, the costliest frame %.1f us of CPU, the slowest %.1f us wall (the first %.1f us), median %.1f us\n",
                    static_cast<unsigned long long>(r.sampler_builds), static_cast<unsigned long long>(r.sampler_stalls), r.source_cpu_us_max, r.source_us_max_after, r.source_us_first,
                    r.source_us_median);
        JAGE_CHECK(r.sampler_builds >= 40);
        char figures[96];
        std::snprintf(figures, sizeof figures, "%llu stalls, the costliest frame %.1f us of CPU", static_cast<unsigned long long>(r.sampler_stalls), r.source_cpu_us_max);
        return jage::test::TimingMeasure{r.sampler_stalls == 0 && r.source_cpu_us_max < 2000, figures};
    });
}

JAGE_TEST(weather, clear_to_storm_moves_every_parameter_under_half_a_percent_a_block) {
    a::WeatherRunDesc d;  // Clear to Storm over 60 s, one more second each side, 60 Hz, the listener 3 m over the sea
    d.rain_layer = false;
    const a::WeatherRunReport r = a::run_weather_audio(d);
    JAGE_CHECK(r.tracks.size() == 7 && r.blocks > 14000);
    for (const a::WeatherRunTrack& t : r.tracks) {
        std::printf("%-16s %10.4f -> %10.4f  max step %.5f (%.4f %% of range, %.4f %% of its excursion) at %.3f s\n", t.name.c_str(), static_cast<double>(t.first),
                    static_cast<double>(t.last), static_cast<double>(t.max_step), 100.0 * static_cast<double>(t.max_step / (t.max - t.min)),
                    100.0 * static_cast<double>(t.max_step / std::max(t.highest - t.lowest, 1e-9f)), t.max_step_at);
        JAGE_CHECK(t.max_step < 0.005f * (t.max - t.min));
        // the range is the engine's choice: against the path the parameter actually takes a staircase still shows
        JAGE_CHECK(t.max_step <= 0.01f * (t.highest - t.lowest));
    }
    // every parameter moves: Clear's dry calm to Storm's rain, wind, gusts, fog and sea
    JAGE_CHECK(track(r, a::kWeatherRain).first == 0 && track(r, a::kWeatherRain).last == 1);
    JAGE_CHECK(track(r, a::kWeatherWind).highest > 20 && track(r, a::kWeatherGust).highest > 0.3f && track(r, a::kWeatherFog).last > track(r, a::kWeatherFog).first);
    JAGE_CHECK(track(r, a::kSeaWaveHeight).last > 10 * track(r, a::kSeaWaveHeight).first && track(r, a::kSeaBreaking).last > 0.1f);
    JAGE_CHECK(track(r, a::kSeaSurface).highest - track(r, a::kSeaSurface).lowest > 3);
}

JAGE_TEST(weather, a_rain_layer_fades_in_without_a_dropout) {
    a::WeatherRunDesc d;
    d.seconds = 10;
    const jage::test::TempDir cap_dir("audio-rain-layer");
    d.capture = cap_dir.child("rain.wav");
    const a::WeatherRunReport r = a::run_weather_audio(d);
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(d.capture, out) && out.frames() >= 12 * 48000);
    const std::vector<double> rms = window_rms(out, 256);
    // silent in Clear, the tone's RMS in Storm; rising, no window more than 1 percent below the one before once it is audible
    std::uint32_t dropouts = 0;
    double worst = 0;
    for (std::size_t i = 1; i < rms.size(); ++i) {
        if (rms[i - 1] < 0.01) continue;
        const double drop = (rms[i - 1] - rms[i]) / rms[i - 1];
        worst = std::max(worst, drop);
        if (drop > 0.01) ++dropouts;
    }
    std::printf("rain layer: %zu windows, first %.6f, last %.6f, worst fall %.5f %%, %u dropouts\n", rms.size(), rms.front(), rms.back(), 100 * worst, dropouts);
    JAGE_CHECK(rms.front() < 1e-4 && std::fabs(rms.back() - 0.35355) < 0.002);
    JAGE_CHECK(dropouts == 0);
    JAGE_CHECK(r.dropouts == 0 && r.rms_first < 1e-4f);
    (void)p::remove_file(d.capture);
}

JAGE_TEST(weather, one_and_four_workers_give_the_same_bits) {
    a::WeatherRunDesc d;
    d.zone = true;  // the listener in a zone's blend with a transition of its own: two seas at the point
    d.seconds = 10;
    d.rain_layer = false;
    d.workers = 1;
    const a::WeatherRunReport one = a::run_weather_audio(d);
    d.workers = 4;
    const a::WeatherRunReport four = a::run_weather_audio(d);
    std::printf("workers %u: %016llx, workers %u: %016llx, %u blocks\n", one.workers, static_cast<unsigned long long>(one.hash), four.workers,
                static_cast<unsigned long long>(four.hash), four.blocks);
    JAGE_CHECK(one.workers == 1 && four.workers == 4);
    JAGE_CHECK(one.hash == four.hash && one.blocks == four.blocks);
    bool equal = one.frame_values.size() == four.frame_values.size();
    for (std::size_t i = 0; equal && i < one.frame_values.size(); ++i) {
        const a::WeatherValues& x = one.frame_values[i];
        const a::WeatherValues& y = four.frame_values[i];
        equal = x.rain == y.rain && x.wind == y.wind && x.gust == y.gust && x.fog == y.fog && x.wave_height == y.wave_height && x.surface == y.surface && x.breaking == y.breaking;
    }
    JAGE_CHECK(equal);
    // against its own path every value but the gust's: how much of a front passes in twelve seconds is chance
    for (const a::WeatherRunTrack& t : four.tracks) JAGE_CHECK(t.max_step < 0.005f * (t.max - t.min) && (t.name == a::kWeatherGust || t.max_step <= 0.01f * (t.highest - t.lowest)));
}

// Acceptance: every gustiness 0 to 1 under 0.5 percent of range a block; kGustRate holds the gust where a front rises faster, else exact
JAGE_TEST(weather, every_gustiness_moves_the_gust_under_half_a_percent_a_block) {
    a::WeatherRunDesc d;
    d.seconds = 60;
    d.rain_layer = false;
    bool ok = true;
    d.gustiness = 1;
    for (const double drive : {0.0, 20.0}) {  // a listener that stands hears every front as it is, one that drives into them hears it limited
        d.drive = drive;
        const a::WeatherRunReport r = a::run_weather_audio(d);
        const a::WeatherRunTrack& gust = track(r, a::kWeatherGust);
        std::printf("driving %.0f m/s: gust %.4f to %.4f, max step %.4f %% of range, the front %.3f a second at most, %u frames over the limit, "
                    "target off the front by %.5f at most and %.5f RMS\n", drive, static_cast<double>(gust.lowest), static_cast<double>(gust.highest),
                    100.0 * static_cast<double>(gust.max_step), static_cast<double>(r.gust_raw_rate), r.gust_limited, static_cast<double>(r.gust_max_deviation),
                    static_cast<double>(r.gust_rms_deviation));
        for (const a::WeatherRunTrack& t : r.tracks) ok &= t.max_step < 0.005f * (t.max - t.min);
        ok &= gust.highest > gust.lowest + 0.2f;
        if (drive > 0) ok &= r.gust_raw_rate > a::kGustRate && r.gust_limited > 0;
        else ok &= r.gust_limited == 0 && r.gust_max_deviation == 0;
    }
    JAGE_CHECK(ok);
}

// Six seconds from Clear to Storm: the clouds close over the showers and the rain everywhere takes over, for the ear without a step
JAGE_TEST(weather, a_quick_change_to_storm_moves_the_rain_under_half_a_percent_a_block) {
    a::WeatherRunDesc d;
    d.seconds = 6;
    d.rain_layer = false;
    const a::WeatherRunReport r = a::run_weather_audio(d);
    const a::WeatherRunTrack& rain = track(r, a::kWeatherRain);
    std::printf("the rain from %.2f to %.2f in 6 s, at most %.4f %% of its range a block\n", static_cast<double>(rain.first), static_cast<double>(rain.last), 100.0 * static_cast<double>(rain.max_step));
    JAGE_CHECK(rain.first == 0 && rain.last == 1 && rain.max_step < 0.005f);
}

// A listener that jumps from a lull into a front, or drives through one, hears it swell at kGustRate and never in a step
JAGE_TEST(weather, a_listener_that_jumps_hears_the_gust_swell) {
    a::Engine& e = offline();
    a::WeatherValues v;
    v.weather = true;
    v.gust = 0.4f;
    a::apply_weather_values(e, v, 0);
    JAGE_CHECK(std::fabs(a::limit_gust(e, 1.0f, 1.0 / 60) - (0.4f + a::kGustRate / 60)) < 1e-6f);
    JAGE_CHECK(std::fabs(a::limit_gust(e, 0.0f, 1.0 / 60) - (0.4f - a::kGustRate / 60)) < 1e-6f);
    JAGE_CHECK(a::limit_gust(e, 0.41f, 1.0 / 60) == 0.41f);
    // and out of a shower the rain ebbs
    v.rain = 0.8f;
    a::apply_weather_values(e, v, 0);
    JAGE_CHECK(std::fabs(a::limit_rain(e, 0.0f, 1.0 / 60) - (0.8f - a::kRainRate / 60)) < 1e-6f && a::limit_rain(e, 0.79f, 1.0 / 60) == 0.79f);
}

// Bug: every attached world wrote the seven parameters and the last one presented won; only the world whose listener the engine hears writes them
JAGE_TEST(weather, only_the_world_the_engine_hears_writes_the_parameters) {
    a::Engine& e = offline();
    jage::scene::link_builtin_components();
    jage::weather::link_weather_components();
    a::link_components();
    jage::ecs::World heard, other;
    heard.get<jage::weather::Weather>(heard.create<jage::weather::Weather>())->preset = jage::weather::WeatherPreset::Storm;
    other.get<jage::weather::Weather>(other.create<jage::weather::Weather>())->preset = jage::weather::WeatherPreset::Clear;
    (void)heard.create<jage::scene::Transform, a::AudioListener>();
    jage::sim::Simulation sh(heard, 60), so(other, 60);
    a::attach_world(heard);
    a::attach_world(other);
    const auto frames = [&](int n) {
        for (int f = 0; f < n; ++f) {
            (void)sh.run(1);
            (void)so.run(1);
            sh.present(16'666'667);
            so.present(16'666'667);
            a::host_frame(1.0 / 60);
        }
    };
    frames(3);
    const a::ParamId rain = e.find_parameter(a::kWeatherRain);
    // the other world presents last and has no listener: Storm's rain stays
    JAGE_CHECK(a::listener_world() == &heard && e.parameter(rain) == 1.0f);
    // a listener in the world attached last: the engine hears it, and its Clear sky dries the rain
    (void)other.create<jage::scene::Transform, a::AudioListener>();
    frames(3);
    JAGE_CHECK(a::listener_world() == &other && e.parameter(rain) == 0.0f);
    a::detach_world(other);
    a::detach_world(heard);
}

JAGE_TEST(weather, the_listener_reads_the_region_polygon_and_its_fog) {
    jage::weather::link_weather_components();
    jage::spline::link_spline_components();
    const auto* system = jage::schema::find_system("audio.weather");
    JAGE_CHECK(system != nullptr);
    if (!system) return;
    for (auto type : {jage::ecs::type_id<jage::weather::EnvironmentRegion>(), jage::ecs::type_id<jage::spline::Spline>()})
        JAGE_CHECK(std::find(system->reads.begin(), system->reads.end(), type) != system->reads.end());
    jage::ecs::World world;
    (void)world.create<jage::weather::Weather>();
    const auto entity = world.create<jage::scene::Transform, jage::spline::Spline, jage::weather::EnvironmentRegion>();
    auto& shape = *world.get<jage::spline::Spline>(entity);
    shape.closed = true;
    shape.tension = 0;
    shape.points = {{-10,0,-10},{10,0,-10},{10,0,10},{-10,0,10}};
    world.get<jage::weather::EnvironmentRegion>(entity)->fog_density = 0.003f;
    JAGE_CHECK(a::weather_values(world, 0, 60, {0, 2, 0}).fog == 0.003f);
    JAGE_CHECK(a::weather_values(world, 0, 60, {30, 2, 0}).fog != 0.003f);
}

// Acceptance (manual 37, "Dry volumes"): a listener in a dry room below the sea is not under water; beside the room it is.
JAGE_TEST(weather, a_dry_room_below_the_sea_is_not_under_water) {
    jage::scene::link_builtin_components();
    jage::weather::link_weather_components();
    jage::water::link_water_components();
    jage::ecs::World world;
    (void)world.create<jage::weather::Weather>();
    (void)world.create<jage::scene::Transform, jage::water::Ocean>();
    const jage::ecs::Entity room = world.create<jage::scene::Transform, jage::water::WaterExcluder>();
    world.get<jage::water::WaterExcluder>(room)->size = {20, 60, 20};
    const float inside = a::weather_values(world, 0, 60, {0, -20, 0}).surface, beside = a::weather_values(world, 0, 60, {40, -20, 0}).surface;
    JAGE_CHECK(inside > 10 && beside < -10);
}

// Under a broken sky a listener hears the rain that falls where it stands, and nothing between two showers.
JAGE_TEST(weather, a_listener_between_two_showers_hears_no_rain) {
    jage::scene::link_builtin_components();
    jage::weather::link_weather_components();
    jage::ecs::World world;
    jage::weather::Weather& w = *world.get<jage::weather::Weather>(world.create<jage::weather::Weather>());
    w.preset = jage::weather::WeatherPreset::Custom;
    w.cloud_coverage = 0.45f;
    w.rain = 0.8f;
    int dry = 0, wet = 0, between = 0;
    float most = 0;
    bool same = true;
    for (int k = 0; k < 400; ++k) {
        const jage::schema::Vec3 at{static_cast<float>(k % 20) * 900.0f, 2, static_cast<float>(k / 20) * 900.0f};
        const float rain = a::weather_values(world, 6000, 60, at).rain;
        same &= rain == jage::weather::resolve(world, 6000, 60, at).rain;
        most = std::max(most, rain);
        (!(rain > 0) ? dry : rain > 0.4f ? wet : between) += 1;
    }
    std::printf("400 listeners 900 m apart under a cover of 0.45: %d hear no rain, %d more than half the weather's, %d less, %.3f at most\n", dry, wet, between, static_cast<double>(most));
    JAGE_CHECK(same && dry > 100 && wet > 20 && most <= 0.8f);
    w.rain_source = jage::weather::RainSource::Everywhere;
    JAGE_CHECK(a::weather_values(world, 6000, 60, {0, 2, 0}).rain == 0.8f && a::weather_values(world, 6000, 60, {5400, 2, 900}).rain == 0.8f);
}

JAGE_TEST(weather, the_values_are_a_pure_function_of_step_and_position) {
    jage::scene::link_builtin_components();
    jage::weather::link_weather_components();
    jage::water::link_water_components();
    jage::ecs::World world;
    const jage::ecs::Entity we = world.create<jage::weather::Weather>();
    jage::weather::Weather& w = *world.get<jage::weather::Weather>(we);
    w.preset = jage::weather::WeatherPreset::Clear;
    w.target = jage::weather::WeatherPreset::Storm;
    w.transition_start = 60;
    w.transition_seconds = 60;
    const jage::ecs::Entity oe = world.create<jage::scene::Transform, jage::water::Ocean>();
    const jage::schema::Vec3 at{0, 3, 0};
    // forwards, backwards and out of order: the same step and point give the same bits
    std::vector<std::uint64_t> steps;
    for (std::uint64_t s = 0; s <= 3720; s += 37) steps.push_back(s);
    std::vector<a::WeatherValues> forwards;
    for (std::uint64_t s : steps) forwards.push_back(a::weather_values(world, s, 60, at));
    bool same = true;
    for (std::size_t i = steps.size(); i-- > 0;) {
        const a::WeatherValues v = a::weather_values(world, steps[i], 60, at);
        const a::WeatherValues& f = forwards[i];
        same &= v.rain == f.rain && v.wind == f.wind && v.gust == f.gust && v.fog == f.fog && v.wave_height == f.wave_height && v.surface == f.surface && v.breaking == f.breaking;
    }
    JAGE_CHECK(same && forwards.front().weather && forwards.front().sea);
    // the sea's values are the continuous sea state's: the growth law's Hs and Monahan's share of the wind resolved at the point
    const a::WeatherValues mid = a::weather_values(world, 60 + 1830, 60, at);
    const jage::weather::ResolvedWeather r = jage::weather::resolve(world, 60 + 1830, 60, at);
    const jage::water::SeaState sea = jage::water::sea_state(*world.get<jage::water::Ocean>(oe), r);
    JAGE_CHECK(mid.wave_height == jage::water::growth_law_wave_height(sea) && mid.breaking == jage::water::whitecap_share(sea.wind_speed));
    JAGE_CHECK(mid.rain == r.rain && mid.fog == r.fog_density);
    // a fog layer (manual 38, "The fog layer"): weather.fog is the haze at sea level plus the layer at the listener, thinner above it
    w.preset = jage::weather::WeatherPreset::Custom;
    w.transition_seconds = 0;
    w.fog_density = 0.0002f;
    w.fog_layer_density = 0.0039f;
    w.fog_layer_height = 150;
    const float low = a::weather_values(world, 0, 60, at).fog, high = a::weather_values(world, 0, 60, {0, 300, 0}).fog;
    std::printf("weather.fog in a fog layer of 0.0039 per m and 150 m: %.6f at 3 m, %.6f at 300 m\n", static_cast<double>(low), static_cast<double>(high));
    JAGE_CHECK(std::fabs(low - (0.0002f + 0.0039f * std::exp(-3.0f / 150.0f))) < 1e-7f);
    JAGE_CHECK(std::fabs(high - (0.0002f + 0.0039f * std::exp(-2.0f))) < 1e-7f);
    // a scene that keeps its own fog hears none of the weather's
    w.fog_source = jage::weather::FogSource::Environment;
    JAGE_CHECK(a::weather_values(world, 0, 60, at).fog == 0);
}
