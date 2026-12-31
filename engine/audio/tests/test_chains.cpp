// Effect chains in the mixer (manual 30, "Effect chains"): bus inserts and zone chains, live parameters, snapshots of effect
// parameters, structural swaps, the mixer document's version 2 and the tier switch of convolution.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/profile_recording.hpp"
#include "jage/test/timing.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "director.hpp"

namespace a = jage::audio;
namespace j = jage::core::json;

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

j::Value parse(const char* text) {
    j::Value v;
    j::ParseError pe;
    JAGE_CHECK(j::parse(text, v, pe));
    return v;
}

a::ClipRef sine(float hz, const char* name) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(48000 * 2);
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = 0.25f * std::sin(6.2831853f * hz * static_cast<float>(i) / 48000.0f);
    std::string error;
    return a::make_clip(c, a::ClipFormat::Float32, name, error);
}

// a looping 2D tone on bus `bus`, the capture of its master output in `out` over `frames` director frames of 1/60 s
void render(a::Engine& e, int frames, std::vector<float>* out = nullptr) {
    for (int i = 0; i < frames; ++i) {
        e.frame(1.0 / 60);
        if (out == nullptr) continue;
        for (const a::Engine::ParameterBlock& b : e.take_parameter_trace()) out->push_back(b.rms);
    }
}

a::VoiceHandle tone_on(a::Engine& e, const char* bus, float hz) {
    a::PlaybackParams p;
    p.bus = bus;
    p.loop = true;
    p.spatial = a::SpatialMode::TwoD;
    return e.play(sine(hz, "tone"), p);
}

// a tone of `seconds` on `bus`, once
void burst_on(a::Engine& e, const char* bus, double seconds, double silence = 0, float reverb_send = 1) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    const std::size_t loud = static_cast<std::size_t>(48000 * seconds);
    c.samples.resize(loud + static_cast<std::size_t>(48000 * silence));
    for (std::size_t i = 0; i < loud; ++i) c.samples[i] = 0.5f * std::sin(6.2831853f * 750 * static_cast<float>(i) / 48000.0f);
    std::string error;
    a::PlaybackParams p;
    p.bus = bus;
    p.spatial = a::SpatialMode::TwoD;
    p.reverb_send = reverb_send;
    (void)e.play(a::make_clip(c, a::ClipFormat::Float32, "burst", error), p);
}

// a response of `seconds` of noise, falling 60 dB over twice that; `spike`: a single impulse at its end instead
bool write_response(const std::string& file, double seconds, bool spike = false) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 2;
    const std::size_t frames = static_cast<std::size_t>(48000 * seconds);
    c.samples.assign(frames * 2, 0.0f);
    std::uint32_t x = 1;
    for (std::size_t f = 0; f < frames; ++f)
        for (std::size_t k = 0; k < 2; ++k) {
            x = x * 1664525u + 1013904223u;
            const float noise = static_cast<float>(static_cast<std::int32_t>(x)) / 2147483648.0f;
            c.samples[f * 2 + k] = spike ? (f + 1 == frames ? 0.9f : 0.0f) : 0.9f * noise * std::pow(10.0f, -1.5f * static_cast<float>(f) / static_cast<float>(frames));
        }
    return jage::platform::write_file(file, jage::assets::encode_wav(c, 32));
}

a::EffectDesc convolution(const std::string& path) {
    a::EffectDesc c = a::default_effect(jage::audio::dsp::EffectType::Convolution, "room");
    c.ir_path = path;
    return c;
}

void bus_with(a::Engine& e, const char* id, std::vector<a::EffectDesc> effects) {
    a::BusDesc d;
    d.id = id;
    d.effects = std::move(effects);
    (void)e.define_bus(d);
}

// waits for the clip worker without a frame of the engine
bool loaded(a::Engine& e, const std::string& path) {
    for (int i = 0; i < 20000; ++i) {
        for (const auto& x : e.impl().irs) {
            if (x.path != path) continue;
            if (x.pending == nullptr) return true;
            const std::lock_guard lock(x.pending->mutex);
            if (x.pending->done) return true;
        }
        jage::platform::sleep_ns(1'000'000);
    }
    return false;
}

std::vector<float> run_chain(a::EffectChain& c, const std::vector<float>& mono, std::uint64_t& frame) {
    std::vector<float> out(mono.size());
    std::vector<float> io(512);
    for (std::size_t f = 0; f + 256 <= mono.size(); f += 256, frame += 256) {
        for (std::size_t i = 0; i < 256; ++i) io[i * 2] = io[i * 2 + 1] = mono[f + i];
        c.process(io.data(), 256, frame);
        for (std::size_t i = 0; i < 256; ++i) out[f + i] = io[i * 2];
    }
    return out;
}

// the largest change of the block RMS between two consecutive blocks
float largest_step(const std::vector<float>& rms) {
    float m = 0;
    for (std::size_t i = 1; i < rms.size(); ++i) m = std::max(m, std::fabs(rms[i] - rms[i - 1]));
    return m;
}
// the largest step a level ramp in dB over `blocks` blocks takes: its whole change in dB spread evenly, at the louder end, with a margin
float ramp_step(const std::vector<float>& rms, std::size_t blocks) {
    float lo = rms.front(), hi = rms.front();
    for (const float x : rms) { lo = std::min(lo, x); hi = std::max(hi, x); }
    if (!(lo > 0) || !(hi > lo)) return 0;
    const float db_per_block = 20 * std::log10(hi / lo) / static_cast<float>(std::max<std::size_t>(1, blocks));
    return 1.5f * hi * (1 - std::pow(10.0f, -db_per_block / 20));
}

const char* kMixer = R"({"format": "jage-audio-mixer", "version": 2,
  "buses": [{"id": "sfx", "parent": "master", "volume": 1,
             "effects": [{"id": "tone", "type": "eq", "bands": [{"type": "peak", "hz": 750, "gain_db": 6, "q": 1}]},
                         {"id": "comp", "type": "compressor", "threshold_db": -12, "ratio": 4}]}],
  "snapshots": [{"name": "under", "buses": [{"bus": "sfx", "volume_db": 0, "effects": {"comp": {"threshold_db": -40}}}]},
                {"name": "plain", "buses": [{"bus": "sfx", "volume_db": 0}]}],
  "environment": {"return_bus": "master", "diffraction": [[0, 0], [1, 0.8]]}})";

}  // namespace

// Acceptance: a mixer document of version 1 loads, version 2 round-trips, and one above 2 is refused.
JAGE_TEST(chains, the_mixed_block_is_inside_the_recording) {
    namespace platform = jage::platform;
    auto& e = offline();
    const jage::test::TempDir dir("trace-audio");
    platform::ProfileRecorder recorder;
    const auto start = jage::core::now();
    JAGE_CHECK(recorder.start(dir.path(), false));
    render(e, 2);
    const auto length = jage::core::now() - start;
    recorder.finish();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) platform::sleep_ns(1'000'000);
    platform::Recording capture;
    std::string error;
    JAGE_CHECK(platform::read_recording(recorder.path(), capture, error));
    int blocks = 0;
    for (const auto& r : capture.rows) if (std::string_view(r.name) == "audio.mix") {
        ++blocks;
        JAGE_CHECK(r.start >= 0 && r.end <= length + 100'000'000);
    }
    JAGE_CHECK(blocks > 0);
}

JAGE_TEST(chains, mixer_document_versions_1_and_2_load_and_2_round_trips) {
    a::Engine& e = offline();
    std::string error;
    JAGE_CHECK(e.load_mixer(parse(R"({"format": "jage-audio-mixer", "version": 1, "buses": [{"id": "music", "volume": 0.5}]})"), error));
    JAGE_CHECK(e.find_bus("music") != 0xFFFFFFFFu);
    e.reset();
    JAGE_CHECK(e.load_mixer(parse(kMixer), error));
    const j::Value written = e.mixer_json();
    std::printf("    written: %s\n", j::write_line(written).c_str());
    JAGE_CHECK(written.find("version")->as_double() == 2);
    e.reset();
    JAGE_CHECK(e.load_mixer(written, error));
    JAGE_CHECK(j::write(e.mixer_json()) == j::write(written));
    const a::BusId sfx = e.find_bus("sfx");
    JAGE_CHECK(e.effect(sfx, "comp", "ratio") == 4.0f && e.effect(sfx, "tone", "b0_gain_db") == 6.0f);
    JAGE_CHECK(!e.load_mixer(parse(R"({"format": "jage-audio-mixer", "version": 3})"), error) && error.find("version 3") != std::string::npos);
    JAGE_CHECK(!e.load_mixer(parse(R"({"version": 2, "buses": [{"id": "x", "effects": [{"id": "a", "type": "flanger"}]}]})"), error));
    std::printf("    refused: %s\n", error.c_str());
}

// Acceptance: set_effect with a ramp produces no step above the ramp's and swaps no chain.
JAGE_TEST(chains, a_live_parameter_ramps_without_a_step_or_a_swap) {
    a::Engine& e = offline();
    std::string error;
    JAGE_CHECK(e.load_mixer(parse(kMixer), error));
    (void)tone_on(e, "sfx", 750);  // four whole periods a 256-frame block: a steady block RMS
    render(e, 30);
    const std::uint64_t swaps = e.chain_swaps();
    e.trace_parameters(true);
    (void)e.take_parameter_trace();
    std::vector<float> rms;
    render(e, 10, &rms);
    const float steady = largest_step(rms);
    rms.clear();
    JAGE_CHECK(e.set_effect(e.find_bus("sfx"), "tone", "b0_gain_db", -18, 0.5));
    render(e, 45, &rms);
    e.trace_parameters(false);
    const float ramped = largest_step(rms);
    const float allowed = ramp_step(rms, 24000 / 256) + steady + 1e-4f;
    std::printf("    largest block step: steady %.5f, while the eq gain ramps 24 dB over 0.5 s %.5f (the ramp allows %.5f); swaps %llu -> %llu\n", static_cast<double>(steady), static_cast<double>(ramped), static_cast<double>(allowed),
                static_cast<unsigned long long>(swaps), static_cast<unsigned long long>(e.chain_swaps()));
    JAGE_CHECK(e.chain_swaps() == swaps);
    JAGE_CHECK(e.effect(e.find_bus("sfx"), "tone", "b0_gain_db") == -18.0f);
    JAGE_CHECK(ramped <= allowed);
    JAGE_CHECK(rms.back() < rms.front() * 0.5f);
}

// Acceptance: a snapshot transition of effect parameters produces no step above the ramp's and swaps no chain.
JAGE_TEST(chains, a_snapshot_transition_moves_effect_parameters_without_a_step_or_a_swap) {
    a::Engine& e = offline();
    std::string error;
    JAGE_CHECK(e.load_mixer(parse(kMixer), error));
    (void)tone_on(e, "sfx", 750);
    render(e, 30);
    const std::uint64_t swaps = e.chain_swaps();
    e.trace_parameters(true);
    (void)e.take_parameter_trace();
    std::vector<float> rms;
    JAGE_CHECK(e.transition_to("under", 1.0f));
    render(e, 75, &rms);
    e.trace_parameters(false);
    const a::Engine::Impl& m = e.impl();
    float threshold = 0;
    for (const auto& b : m.buses) for (const auto& f : b.fx) if (b.desc.id == "sfx") threshold = f.value;
    const float allowed = ramp_step(rms, 48000 / 256) + 1e-3f;
    std::printf("    threshold after the transition %.2f dB, largest block step %.5f (the ramp allows %.5f), swaps %llu -> %llu\n", static_cast<double>(threshold), static_cast<double>(largest_step(rms)),
                static_cast<double>(allowed), static_cast<unsigned long long>(swaps), static_cast<unsigned long long>(e.chain_swaps()));
    JAGE_CHECK(std::fabs(threshold + 40) < 1e-3f);
    JAGE_CHECK(e.chain_swaps() == swaps);
    JAGE_CHECK(largest_step(rms) <= allowed);
    JAGE_CHECK(rms.back() < rms.front());  // the lower threshold compresses the tone
}

// Bug: a switch was ramped like a number, so a band on its way from peak to notch was a shelf, a low-pass and a high-pass in between.
JAGE_TEST(chains, a_switch_takes_no_value_between_two) {
    std::string error;
    a::EffectDesc eq = a::default_effect(jage::audio::dsp::EffectType::Eq, "tone");
    eq.values[static_cast<std::size_t>(jage::audio::dsp::effect_param_index(eq.type, "bands"))] = 1;
    eq.values[1] = 750;
    eq.values[3] = 4;
    a::EffectChain chain;
    JAGE_CHECK(chain.build(a::EffectChainDesc{"c", {eq}}, 48000, 2, false, {}, true, error));
    const auto tone = [](double hz) {
        std::vector<float> x(256 * 200);
        for (std::size_t i = 0; i < x.size(); ++i) x[i] = static_cast<float>(0.25 * std::sin(6.283185307179586 * hz * static_cast<double>(i) / 48000));
        return x;
    };
    std::uint64_t frame = 0;
    chain.set(0, 0, 5, 48000);
    // 3 kHz passes a peak of 0 dB and a notch at 750 Hz, a low-pass there takes 24 dB
    const std::vector<float> high = run_chain(chain, tone(3000), frame);
    float least = 1;
    for (std::size_t k = 1; k < 200; ++k) {
        float peak = 0;
        for (std::size_t i = 0; i < 256; ++i) peak = std::max(peak, std::fabs(high[k * 256 + i]));
        least = std::min(least, peak);
    }
    const std::vector<float> low = run_chain(chain, tone(750), frame);
    float left = 0;
    for (std::size_t i = low.size() - 4800; i < low.size(); ++i) left = std::max(left, std::fabs(low[i]));
    std::printf("    on the way to a notch 3 kHz keeps %.4f of 0.25, at its end 750 Hz has %.4f\n", static_cast<double>(least), static_cast<double>(left));
    JAGE_CHECK(least > 0.23f && left < 0.01f);

    // a snapshot's transition turns it at half its time
    a::Engine& e = offline();
    JAGE_CHECK(e.load_mixer(parse(R"({"format": "jage-audio-mixer", "version": 2,
      "buses": [{"id": "sfx", "parent": "master", "volume": 1, "effects": [{"id": "tone", "type": "eq", "bands": [{"type": "peak", "hz": 750, "gain_db": 0, "q": 4}]}]}],
      "snapshots": [{"name": "notched", "buses": [{"bus": "sfx", "volume_db": 0, "effects": {"tone": {"b0_type": 5}}}]}]})"), error));
    const a::BusId sfx = e.find_bus("sfx");
    render(e, 2);
    JAGE_CHECK(e.transition_to("notched", 1.0f));
    int turned = -1;
    bool between = false;
    for (int i = 0; i < 75; ++i) {
        render(e, 1);
        const float v = e.effect(sfx, "tone", "b0_type");
        between = between || (v != 0 && v != 5);
        if (v == 5 && turned < 0) turned = i;
    }
    std::printf("    the snapshot turned it in frame %d of 60\n", turned);
    JAGE_CHECK(!between && turned >= 28 && turned <= 31);
}

// Acceptance: each effect on a bus is its reference render, the effect's own code over the dry bus (its numbers are in audio.effects).
JAGE_TEST(chains, each_effect_on_a_bus_is_its_reference_render) {
    namespace dsp = jage::audio::dsp;
    const auto heard = [](std::vector<a::EffectDesc> effects) {
        a::Engine& e = offline();
        bus_with(e, "fx", std::move(effects));
        render(e, 2);
        std::vector<float> samples;
        std::uint32_t rate = 0, channels = 0;
        std::string error;
        JAGE_CHECK(e.start_tap([&samples](std::span<const float> s) { samples.insert(samples.end(), s.begin(), s.end()); }, rate, channels, error));
        burst_on(e, "fx", 0.25, 0, 0);
        render(e, 30);
        e.stop_tap();
        JAGE_CHECK(channels == 2 && samples.size() >= 40000);
        return samples;
    };
    const std::vector<float> dry = heard({});
    const auto check = [&](auto effect, dsp::EffectType type, std::initializer_list<std::pair<const char*, float>> values) {
        a::EffectDesc desc = a::default_effect(type, "e");
        for (const auto& [name, value] : values) desc.values[static_cast<std::size_t>(dsp::effect_param_index(type, name))] = value;
        for (std::uint32_t i = 0; i < dsp::effect_params(type).size(); ++i) effect.set(i, desc.values[i]);
        effect.prepare(48000, 2, 512);
        std::vector<float> want = dry;
        for (std::size_t f = 0; f < want.size() / 2; f += 256) effect.process(want.data() + f * 2, static_cast<std::uint32_t>(std::min<std::size_t>(256, want.size() / 2 - f)), 2);
        const std::vector<float> got = heard({desc});
        float apart = 0, moved = 0;
        for (std::size_t i = 0; i < std::min(got.size(), want.size()); ++i) {
            apart = std::max(apart, std::fabs(got[i] - want[i]));
            moved = std::max(moved, std::fabs(got[i] - dry[i]));
        }
        std::printf("    %s: %.2g from its reference, %.3f from the dry bus\n", std::string(dsp::effect_type_name(type)).c_str(), static_cast<double>(apart), static_cast<double>(moved));
        JAGE_CHECK(got.size() == want.size() && apart < 1e-4f && moved > 0.01f);
    };
    // the oscillators stand still: they run from the chain's first block, the tap from a later one
    check(dsp::ParametricEq{}, dsp::EffectType::Eq, {{"bands", 1.0f}, {"b0_hz", 750.0f}, {"b0_gain_db", 3.0f}});
    check(dsp::Compressor{}, dsp::EffectType::Compressor, {{"threshold_db", -30.0f}});
    check(dsp::Echo{}, dsp::EffectType::Echo, {{"time_ms", 40.0f}});
    check(dsp::Distortion{}, dsp::EffectType::Distortion, {});
    check(dsp::Chorus{}, dsp::EffectType::Chorus, {{"rate_hz", 0.0f}});
    check(dsp::Phaser{}, dsp::EffectType::Phaser, {{"rate_hz", 0.0f}});
}

// Acceptance: a structural edit swaps the chain once, a value edit of the same structure does not.
JAGE_TEST(chains, a_structural_edit_swaps_once) {
    a::Engine& e = offline();
    std::string error;
    JAGE_CHECK(e.load_mixer(parse(kMixer), error));
    (void)tone_on(e, "sfx", 1000);
    render(e, 10);
    const std::uint64_t swaps = e.chain_swaps();
    a::BusDesc d;
    d.id = "sfx";
    d.effects = {a::default_effect(jage::audio::dsp::EffectType::Eq, "tone"), a::default_effect(jage::audio::dsp::EffectType::Compressor, "comp")};
    d.effects[1].values[0] = -30;
    (void)e.define_bus(d);
    render(e, 5);
    const std::uint64_t after_values = e.chain_swaps();
    d.effects.push_back(a::default_effect(jage::audio::dsp::EffectType::Echo, "echo"));
    (void)e.define_bus(d);
    render(e, 5);
    std::printf("    swaps: %llu, after a value edit %llu, after adding an echo %llu; levels %zu\n", static_cast<unsigned long long>(swaps), static_cast<unsigned long long>(after_values),
                static_cast<unsigned long long>(e.chain_swaps()), e.buses()[e.find_bus("sfx")].effects.size());
    JAGE_CHECK(after_values == swaps);
    JAGE_CHECK(e.chain_swaps() == swaps + 1);
    JAGE_CHECK(e.buses()[e.find_bus("sfx")].effects.size() == 3);
}

// Acceptance: a zone's chain runs in its reverb slot in place of the FDN, and its levels are in the environment.
JAGE_TEST(chains, a_zone_chain_runs_in_its_slot) {
    a::Engine& e = offline();
    a::EffectChainDesc room;
    room.id = "env/booth";
    room.effects = {a::default_effect(jage::audio::dsp::EffectType::Reverb, "verb"), a::default_effect(jage::audio::dsp::EffectType::Echo, "slap")};
    const a::Engine::ChainId id = e.define_chain(room);
    a::ZoneState z;
    z.entity = 7;
    z.shape = a::AudioShape::Sphere;
    z.radius = 10;
    z.blend = 1;
    z.behaviours = a::kZoneReverb;
    z.reverb = a::ReverbPreset::Room;
    z.reverb_params = a::reverb_preset(a::ReverbPreset::Room);
    z.chain = id;
    const a::ZoneState zones[] = {z};
    a::EnvironmentFrame f;
    f.zones = zones;
    a::Listener l;
    e.set_listener(l, true);
    (void)tone_on(e, "", 500);
    for (int i = 0; i < 45; ++i) { e.set_environment(f); e.frame(1.0 / 60); }
    const a::EnvironmentState& env = e.environment();
    std::printf("    slot 0: chain %u, %zu levels, slot peak %.5f, after the reverb %.5f, after the echo %.5f, sends %u\n", env.slots[0].chain, env.slots[0].levels.size(), static_cast<double>(env.slots[0].peak),
                env.slots[0].levels.empty() ? 0.0 : static_cast<double>(env.slots[0].levels[0].peak), env.slots[0].levels.size() < 2 ? 0.0 : static_cast<double>(env.slots[0].levels[1].peak), env.sends);
    JAGE_CHECK(env.slots[0].owner == a::SlotOwner::Zone && env.slots[0].chain == id);
    JAGE_CHECK(env.slots[0].levels.size() == 2 && env.slots[0].levels[1].peak > 1e-4f);
}

// Acceptance: with convolution off (a quality tier) a convolution runs its FDN fallback, and back on it builds its convolver again.
JAGE_TEST(chains, convolution_off_runs_the_fdn_fallback) {
    a::Engine& e = offline();
    a::BusDesc d;
    d.id = "sfx";
    a::EffectDesc c = a::default_effect(jage::audio::dsp::EffectType::Convolution, "room");
    c.ir_path = "missing.ir.wav";
    d.effects = {c};
    (void)e.define_bus(d);
    (void)tone_on(e, "sfx", 500);
    render(e, 20);
    const std::uint64_t swaps = e.chain_swaps();
    e.set_convolution(false);
    render(e, 3);
    std::printf("    convolution off: swaps %llu -> %llu, sfx peak %.5f\n", static_cast<unsigned long long>(swaps), static_cast<unsigned long long>(e.chain_swaps()),
                static_cast<double>(e.buses()[e.find_bus("sfx")].effects[0].peak));
    JAGE_CHECK(!e.convolution() && e.chain_swaps() == swaps + 1);
    JAGE_CHECK(e.buses()[e.find_bus("sfx")].effects[0].peak > 1e-4f);
    e.set_convolution(true);
    render(e, 3);
    JAGE_CHECK(e.chain_swaps() == swaps + 2);
}

// A quality tier's audio keys reach the engine and are audio's own: audio.convolution turns convolution off, audio.reverb_slots limits the slots.
JAGE_TEST(chains, a_quality_tier_sets_convolution_and_the_slots_in_use) {
    a::Engine& e = offline();
    JAGE_CHECK(jage::core::owned_tier_key("audio.convolution") && jage::core::owned_tier_key("audio.reverb_slots") && !jage::core::owned_tier_key("shadows.filter"));
    const j::Value settings = parse(R"({"quality": {"tiers": {"low": {"audio.convolution": false, "audio.reverb_slots": 2}, "high": {}}}})");
    a::apply_quality_tier(settings, "low");
    std::vector<a::ZoneState> zones;
    for (int i = 0; i < 4; ++i) {
        a::ZoneState z;
        z.entity = static_cast<std::uint64_t>(i + 1);
        z.shape = a::AudioShape::Sphere;
        z.radius = 20;
        z.blend = 40;
        z.priority = i;
        z.behaviours = a::kZoneReverb;
        z.reverb_params = a::reverb_preset(a::ReverbPreset::Room);
        zones.push_back(z);
    }
    a::EnvironmentFrame f;
    f.zones = zones;
    a::Listener l;
    e.set_listener(l, true);
    for (int i = 0; i < 3; ++i) { e.set_environment(f); e.frame(1.0 / 60); }
    std::printf("    tier low: convolution %d, slots %zu\n", e.convolution() ? 1 : 0, e.environment().slots.size());
    JAGE_CHECK(!e.convolution() && e.environment().slots.size() == 2);
    a::apply_quality_tier(settings, "high");
    for (int i = 0; i < 3; ++i) { e.set_environment(f); e.frame(1.0 / 60); }
    JAGE_CHECK(e.convolution() && e.environment().slots.size() == e.desc().reverb_slots);
}

// Bug: a response that finished loading built every convolution chain again and cut their tails; one whose asker was gone did so every frame.
JAGE_TEST(chains, a_finished_response_cuts_no_tail_and_swaps_no_chain) {
    a::Engine& e = offline();
    e.impl().project.clear();
    const jage::test::TempDir dir("chain-responses");
    const std::string hall = dir.path() + "/hall.wav", booth = dir.path() + "/booth.wav", gone = dir.path() + "/gone.wav";
    JAGE_CHECK(write_response(hall, 3) && write_response(booth, 0.5) && write_response(gone, 0.5));
    bus_with(e, "sfx", {convolution(hall)});
    render(e, 2);
    const std::uint64_t first = e.chain_swaps();
    { const bool ok = loaded(e, hall); JAGE_CHECK(ok); if (!ok) return; }
    render(e, 2);
    std::printf("    swaps %llu -> %llu as the response came\n", static_cast<unsigned long long>(first), static_cast<unsigned long long>(e.chain_swaps()));
    JAGE_CHECK(e.chain_swaps() == first);
    burst_on(e, "sfx", 0.2);
    render(e, 24);
    bus_with(e, "voice", {convolution(booth)});
    render(e, 1);
    { const bool ok = loaded(e, booth); JAGE_CHECK(ok); if (!ok) return; }
    e.trace_parameters(true);
    (void)e.take_parameter_trace();
    std::vector<float> before, after;
    render(e, 1, &before);  // the finished load is taken in this frame, heard from the next on
    render(e, 6, &after);
    e.trace_parameters(false);
    const float was = before.empty() ? 0 : *std::max_element(before.begin(), before.end()), is = after.empty() ? 0 : *std::max_element(after.begin(), after.end());
    const float last = after.empty() ? 0 : after.back();
    std::printf("    the hall's tail: %.5f, then %.5f to %.5f\n", static_cast<double>(was), static_cast<double>(is), static_cast<double>(last));
    JAGE_CHECK(was > 1e-3f && last > 0.3f * was);
    bus_with(e, "voice", {convolution(gone)});
    render(e, 1);
    bus_with(e, "voice", {});
    { const bool ok = loaded(e, gone); JAGE_CHECK(ok); if (!ok) return; }
    render(e, 2);
    const std::uint64_t swaps = e.chain_swaps();
    render(e, 10);
    JAGE_CHECK(e.chain_swaps() == swaps);
}

// Bug: a response was kept without its rate, so an engine started again at 44.1 kHz played the 48 kHz spectra.
JAGE_TEST(chains, a_restart_at_another_rate_loads_the_response_again) {
    a::Engine& e = offline();
    e.impl().project.clear();
    const jage::test::TempDir dir("chain-rate");
    const std::string hall = dir.path() + "/hall.wav";
    JAGE_CHECK(write_response(hall, 0.5));
    bus_with(e, "sfx", {convolution(hall)});
    render(e, 2);
    { const bool ok = loaded(e, hall); JAGE_CHECK(ok); if (!ok) return; }
    render(e, 2);
    e.stop();
    // Bug: stop() freed the running chains and left the buses pointing at them
    bool left = false;
    for (const auto& b : e.impl().buses) left = left || b.chain != nullptr;
    JAGE_CHECK(!left);
    if (!left) JAGE_CHECK(e.buses()[e.find_bus("sfx")].effects.empty());
    a::EngineDesc d;
    d.device = "offline";
    d.rate = 44100;
    std::string error;
    { const bool ok = e.start(d, error); JAGE_CHECK(ok); if (!ok) return; }
    render(e, 2);
    { const bool ok = loaded(e, hall); JAGE_CHECK(ok); if (!ok) return; }
    render(e, 2);
    const auto& irs = e.impl().irs;
    JAGE_CHECK(irs.size() == 1 && irs[0].ir != nullptr && irs[0].ir->spectra != nullptr && irs[0].ir->spectra->rate == 44100);
    e.stop();
}

// Bugs: after one build the shipped blob stood in for the edited source of a project; a document's absolute path left the project.
JAGE_TEST(chains, a_projects_response_comes_from_its_source_and_from_inside_the_project) {
    const jage::test::TempDir dir("chain-project", false);
    const std::string project = dir.path() + "/game", source = project + "/assets/hall.ir.wav", outside = dir.path() + "/outside.wav";
    JAGE_CHECK(jage::platform::create_directories(project + "/assets") && jage::platform::create_directories(project + "/cache/audio") && write_response(source, 0.5) && write_response(outside, 0.25));
    // an earlier build's blob, of a longer response
    std::vector<float> noise(48000 * 2, 0.25f);
    std::vector<std::uint8_t> blob;
    jage::assets::ImpulseResponseInfo info;
    std::string error;
    JAGE_CHECK(jage::assets::derive_impulse_response(noise, 2, 48000, {}, blob, info, error) && jage::platform::write_file(project + "/cache/audio/hall.blob", blob));
    JAGE_CHECK(jage::platform::write_text(project + "/" + std::string(a::kImpulseResponseTablePath),
                                          R"({"format": "jage-impulse-responses", "version": 1, "responses": {"assets/hall.ir.wav": "cache/audio/hall.blob"}})"));
    const auto edited = a::load_impulse_response(project, 0, "hall.ir.wav", 48000);
    std::printf("    from the source: %u frames %s\n", edited->frames, edited->error.c_str());
    JAGE_CHECK(edited->spectra != nullptr && edited->frames == 24000);
    const auto absolute = a::load_impulse_response(project, 0, outside, 48000);
    std::printf("    an absolute path: %s\n", absolute->error.c_str());
    JAGE_CHECK(absolute->spectra == nullptr && !absolute->error.empty());
    JAGE_CHECK(jage::platform::remove_file(source));
    const auto shipped = a::load_impulse_response(project, 0, "hall.ir.wav", 48000);
    std::printf("    from the blob: %u frames %s; source %d, table %d, blob %d\n", shipped->frames, shipped->error.c_str(), jage::platform::exists(source),
                jage::platform::exists(project + "/" + std::string(a::kImpulseResponseTablePath)), jage::platform::exists(project + "/cache/audio/hall.blob"));
    JAGE_CHECK(shipped->spectra != nullptr && shipped->frames == 48000);
}

// Bugs: a project behind a link found no shipped response; a table that did not read once left every convolution on the FDN until the restart.
JAGE_TEST(chains, a_shipped_response_is_found_behind_a_link_and_after_a_failed_read) {
    a::Engine& e = offline();
    const jage::test::TempDir dir("chain-shipped");
    const std::string real = dir.path() + "/real", project = dir.path() + "/game", table = real + "/" + std::string(a::kImpulseResponseTablePath);
    std::vector<float> noise(48000 * 2, 0.25f);
    std::vector<std::uint8_t> blob;
    jage::assets::ImpulseResponseInfo info;
    std::string error;
    JAGE_CHECK(jage::platform::create_directories(real + "/assets") && jage::assets::derive_impulse_response(noise, 2, 48000, {}, blob, info, error) && jage::platform::create_directories(table));
    JAGE_CHECK(jage::platform::write_file(real + "/cache/audio/hall.blob", blob));
    const bool linked = jage::platform::create_symlink(real, project);
    if (!linked) std::printf("    no link here: the project as it is\n");
    e.impl().project = linked ? project : real;
    // a folder in the table's place: there, and it does not read
    struct Said { std::mutex mutex; std::vector<std::string> lines; } said;  // the clip worker speaks too
    void* before_user = nullptr;
    const auto before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.subsystem != "audio") return;
        auto& s = *static_cast<Said*>(u);
        const std::lock_guard lock(s.mutex);
        s.lines.emplace_back(d.message);
    }, &said);
    bus_with(e, "sfx", {convolution("hall.ir.wav")});
    render(e, 2);
    const bool first = loaded(e, "hall.ir.wav");
    render(e, 1);
    const bool failed = !e.impl().irs.empty() && e.impl().irs[0].ir != nullptr && e.impl().irs[0].ir->spectra == nullptr;
    const bool wrote = jage::platform::remove_directory(table) &&
                       jage::platform::write_text(table, R"({"format": "jage-impulse-responses", "version": 1, "responses": {"assets/hall.ir.wav": "cache/audio/hall.blob"}})");
    bool ready = false;
    for (int i = 0; i < 5000 && !ready; ++i) {
        render(e, 1);
        ready = !e.impl().irs.empty() && e.impl().irs[0].ir != nullptr && e.impl().irs[0].ir->spectra != nullptr;
        jage::platform::sleep_ns(1'000'000);
    }
    jage::core::set_diagnostic_sink(before, before_user);
    for (const std::string& s : said.lines) std::printf("    %s\n", s.c_str());
    JAGE_CHECK(first && failed && wrote);
    JAGE_CHECK(ready);
    JAGE_CHECK(std::ranges::any_of(said.lines, [](const std::string& s) { return s.find("impulse_responses.json does not read: ") != std::string::npos; }));
    e.impl().project.clear();
    e.reset();
}

// Bug: a snapshot's value was kept as the parameter's own, so after the next bus definition the way back stayed at the snapshot's.
JAGE_TEST(chains, a_snapshots_effect_value_never_becomes_the_authored_one) {
    a::Engine& e = offline();
    std::string error;
    JAGE_CHECK(e.load_mixer(parse(kMixer), error));
    const a::BusId sfx = e.find_bus("sfx");
    render(e, 2);
    JAGE_CHECK(e.transition_to("under", 0));
    render(e, 2);
    JAGE_CHECK(std::fabs(e.effect(sfx, "comp", "threshold_db") + 40) < 1e-3f);
    bus_with(e, "later", {});
    render(e, 2);
    JAGE_CHECK(e.transition_to("plain", 0));
    render(e, 2);
    std::printf("    back at %.2f dB, authored -12\n", static_cast<double>(e.effect(sfx, "comp", "threshold_db")));
    JAGE_CHECK(std::fabs(e.effect(sfx, "comp", "threshold_db") + 12) < 1e-3f);
    // a value set under the snapshot is heard after it, not under it
    JAGE_CHECK(e.transition_to("under", 0));
    render(e, 2);
    JAGE_CHECK(e.set_effect(sfx, "comp", "threshold_db", -20));
    render(e, 2);
    JAGE_CHECK(std::fabs(e.effect(sfx, "comp", "threshold_db") + 40) < 1e-3f);
    JAGE_CHECK(e.transition_to("plain", 0));
    render(e, 2);
    JAGE_CHECK(std::fabs(e.effect(sfx, "comp", "threshold_db") + 20) < 1e-3f);
}

// Bugs: a distortion switched off dropped the 23 frames its dry signal is late, a jump; a bypassed echo froze and played its old line later.
JAGE_TEST(chains, an_effect_switched_off_keeps_its_time) {
    std::string error;
    std::vector<float> in(256 * 60);
    for (std::size_t i = 0; i < in.size(); ++i) in[i] = 0.25f * std::sin(0.05f * static_cast<float>(i));
    a::EffectChain dirt;
    JAGE_CHECK(dirt.build(a::EffectChainDesc{"dirt", {a::default_effect(jage::audio::dsp::EffectType::Distortion, "d")}}, 48000, 2, false, {}, true, error));
    std::uint64_t frame = 0;
    (void)run_chain(dirt, in, frame);
    dirt.set(0, a::kEffectBypass, 1, 0);
    const std::vector<float> off = run_chain(dirt, in, frame);
    const std::size_t late = jage::audio::dsp::Distortion::latency_frames();
    float worst = 0;
    for (std::size_t i = 512; i < off.size(); ++i) worst = std::max(worst, std::fabs(off[i] - in[i - late]));
    std::printf("    a bypassed distortion is %zu frames late within %.6f\n", late, static_cast<double>(worst));
    JAGE_CHECK(worst < 1e-5f);
    a::EffectDesc slap = a::default_effect(jage::audio::dsp::EffectType::Echo, "e");
    slap.values[0] = 100;
    a::EffectChain echo;
    JAGE_CHECK(echo.build(a::EffectChainDesc{"echo", {slap}}, 48000, 2, false, {}, true, error));
    frame = 0;
    (void)run_chain(echo, in, frame);
    echo.set(0, a::kEffectBypass, 1, 0);
    const std::vector<float> silence(48000 / 256 * 256 * 8);
    (void)run_chain(echo, silence, frame);
    echo.set(0, a::kEffectBypass, 0, 0);
    const std::vector<float> on = run_chain(echo, silence, frame);
    float old = 0;
    for (const float x : on) old = std::max(old, std::fabs(x));
    std::printf("    switched on after 8 s of silence: %.6f\n", static_cast<double>(old));
    JAGE_CHECK(old < 1e-3f);
}

// Bug: the first chain on a sounding bus came in at once, without the block's crossfade every other change of a chain has.
JAGE_TEST(chains, the_first_chain_on_a_sounding_bus_fades_in) {
    a::Engine& e = offline();
    bus_with(e, "sfx", {});
    (void)tone_on(e, "sfx", 750);
    render(e, 30);
    // an echo of the delayed sound alone: the bus falls silent until the first repeat
    const a::EffectDesc echo = a::default_effect(jage::audio::dsp::EffectType::Echo, "far");
    e.trace_parameters(true);
    (void)e.take_parameter_trace();
    std::vector<float> rms;
    render(e, 1, &rms);
    bus_with(e, "sfx", {echo});
    render(e, 12, &rms);
    e.trace_parameters(false);
    const float loud = rms.front(), quiet = rms.back();
    std::size_t between = 0;
    for (const float x : rms) between += x > 0.35f * loud && x < 0.85f * loud ? 1 : 0;
    std::printf("    from %.4f to %.4f through %zu blocks between\n", static_cast<double>(loud), static_cast<double>(quiet), between);
    JAGE_CHECK(quiet < 0.2f * loud && between == 1);
}

// Bug: a chain the mixer had not taken yet was lost when the mixer went.
JAGE_TEST(chains, a_mixer_that_goes_frees_the_chains_it_never_took) {
    std::vector<float> samples(4800, 0.0f);
    samples[0] = 1;
    auto ir = std::make_shared<a::ImpulseResponse>();
    ir->spectra = jage::audio::dsp::make_ir_spectra(samples.data(), 4800, 1, 0, 48000);
    const std::weak_ptr<const jage::audio::dsp::IrSpectra> alive = ir->spectra;
    auto mixer = std::make_unique<a::Mixer>(48000, 2);
    auto chain = std::make_unique<a::EffectChain>();
    std::string error;
    JAGE_CHECK(chain->build(a::EffectChainDesc{"c", {convolution("x")}}, 48000, 2, false, {ir}, true, error));
    a::Command c;
    c.type = a::CommandType::Chain;
    c.chain = {};
    c.chain.chain = chain.release();
    JAGE_CHECK(mixer->commands.push(c));
    ir.reset();
    JAGE_CHECK(!alive.expired());
    mixer.reset();
    JAGE_CHECK(alive.expired());
}

// a zone around the listener whose reverb is one echo of 600 ms, without feedback
a::ZoneState echo_zone(a::Engine& e) {
    a::EffectChainDesc canyon;
    canyon.id = "env/canyon";
    canyon.effects = {a::default_effect(jage::audio::dsp::EffectType::Echo, "far")};
    canyon.effects[0].values[0] = 600;
    canyon.effects[0].values[1] = 0;
    a::ZoneState z;
    z.entity = 7;
    z.shape = a::AudioShape::Sphere;
    z.radius = 10;
    z.blend = 1;
    z.behaviours = a::kZoneReverb;
    z.reverb = a::ReverbPreset::Room;
    z.reverb_params = a::reverb_preset(a::ReverbPreset::Room);
    z.chain = e.define_chain(canyon);
    return z;
}

// Bug: a slot went idle before the first repeat of its zone's echo, so a short sound had none.
JAGE_TEST(chains, a_short_sound_is_heard_again_through_a_zones_echo) {
    a::Engine& e = offline();
    const a::ZoneState z = echo_zone(e);
    a::EnvironmentFrame f;
    f.zones = std::span(&z, 1);
    e.set_listener(a::Listener{}, true);
    auto go = [&](int n) { for (int i = 0; i < n; ++i) { e.set_environment(f); e.frame(1.0 / 60); } };
    go(5);
    burst_on(e, "", 0.05);
    go(30);
    const auto& slot = e.environment().slots[0];
    JAGE_CHECK(slot.levels.size() == 1);
    if (slot.levels.empty()) return;
    const float gap = slot.levels[0].peak;
    float back = 0;
    for (int i = 0; i < 15; ++i) { go(1); back = std::max(back, slot.levels[0].peak); }
    std::printf("    before the repeat %.6f, at it %.5f\n", static_cast<double>(gap), static_cast<double>(back));
    JAGE_CHECK(gap < 1e-3f && back > 1e-2f);
}

// Bug: a clip that ended in silence longer than the echo left its slot busy for good, and no other zone ever got it.
JAGE_TEST(chains, a_clip_that_ends_in_silence_leaves_its_zones_slot_free) {
    a::Engine& e = offline();
    const a::ZoneState z = echo_zone(e);
    a::EnvironmentFrame f;
    f.zones = std::span(&z, 1);
    e.set_listener(a::Listener{}, true);
    auto go = [&](int n) { for (int i = 0; i < n; ++i) { e.set_environment(f); e.frame(1.0 / 60); } };
    go(5);
    burst_on(e, "", 0.05, 4);
    go(300);
    const bool held = e.environment().slots[0].owner == a::SlotOwner::Zone;
    f.zones = {};
    go(30);
    std::printf("    the slot half a second after the zone was left: %s\n", e.environment().slots[0].owner == a::SlotOwner::Free ? "free" : "taken");
    JAGE_CHECK(held && e.environment().slots[0].owner == a::SlotOwner::Free);
}
