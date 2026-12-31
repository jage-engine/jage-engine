// `jage audio ir` and the effect benches (manual 30, "Effect chains", "Convolution reverb").
#include "effect_commands.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "chain.hpp"
#include "director.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string arg(std::span<const std::string_view> args, std::string_view name, std::string_view fallback = {}) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
double num(std::span<const std::string_view> args, std::string_view name, double fallback) {
    const std::string v = arg(args, name);
    return v.empty() ? fallback : std::atof(v.c_str());
}
void print(const Value& v) { std::fputs(core::json::write(v).c_str(), stdout); }

Value bands_value(const std::array<float, 8>& decay) {
    static constexpr int kHz[] = {63, 125, 250, 500, 1000, 2000, 4000, 8000};
    Object o;
    for (std::size_t i = 0; i < decay.size(); ++i) o.emplace_back(std::to_string(kHz[i]), Value(static_cast<double>(decay[i])));
    return Value(std::move(o));
}

int cmd_ir_info(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs("usage: jage audio ir info <file>\n", stderr); return 2; }
    const std::string file(args[0]);
    const std::shared_ptr<const ImpulseResponse> ir = load_impulse_response({}, 0, file, 48000);
    if (ir == nullptr || ir->spectra == nullptr) { std::fprintf(stderr, "audio ir info: %s\n", ir != nullptr ? ir->error.c_str() : "no response"); return 1; }
    print(impulse_response_value(*ir));
    return 0;
}

int cmd_ir_make(std::span<const std::string_view> args) {
    const std::string out = arg(args, "--out");
    if (args.empty() || args[0].starts_with("--") || out.empty()) { std::fputs("usage: jage audio ir make <room.json> --out <wav>\n", stderr); return 2; }
    std::string text, error;
    core::json::Value doc;
    core::json::ParseError pe;
    if (!platform::read_text(std::string(args[0]), text) || !core::json::parse(text, doc, pe)) { std::fprintf(stderr, "audio ir make: %s does not read as JSON\n", std::string(args[0]).c_str()); return 1; }
    assets::RoomDescription room;
    std::vector<float> stereo;
    if (!assets::room_description_from_json(doc, room, error) || !assets::make_room_ir(room, stereo, error)) { std::fprintf(stderr, "audio ir make: %s\n", error.c_str()); return 1; }
    assets::AudioClip clip;
    clip.sample_rate = room.rate;
    clip.channels = 2;
    clip.samples = std::move(stereo);
    if (!platform::write_file(out, assets::encode_wav(clip, 16))) { std::fprintf(stderr, "audio ir make: %s does not write\n", out.c_str()); return 1; }
    Object o;
    o.emplace_back("room", Value(room.name));
    o.emplace_back("out", Value(out));
    o.emplace_back("seconds", Value(clip.seconds()));
    print(Value(std::move(o)));
    return 0;
}

// A clip through a response on the convolver the engine runs: the room as heard, written beside the clip as it was (the listening review).
int cmd_ir_render(std::span<const std::string_view> args) {
    const std::string out = arg(args, "--out");
    if (args.size() < 2 || args[0].starts_with("--") || args[1].starts_with("--") || out.empty()) { std::fputs("usage: jage audio ir render <response> <clip> [<clip>]... --out <wav> [--dry <wav>] [--gap S] [--tail S]\n", stderr); return 2; }
    const std::shared_ptr<const ImpulseResponse> ir = load_impulse_response({}, 0, std::string(args[0]), 48000);
    if (ir == nullptr || ir->spectra == nullptr) { std::fprintf(stderr, "audio ir render: %s\n", ir != nullptr ? ir->error.c_str() : "no response"); return 1; }
    // the clips one after another, a gap between them, as one stereo dry signal at 48 kHz
    assets::AudioClip clip;
    clip.sample_rate = 48000;
    clip.channels = 2;
    const double gap = std::max(0.0, num(args, "--gap", 1.0));
    std::string error;
    for (std::size_t i = 1; i < args.size() && !args[i].starts_with("--"); ++i) {
        std::vector<std::uint8_t> bytes;
        assets::AudioClip one;
        if (!platform::read_file(std::string(args[i]), bytes) || !assets::decode_audio(bytes, one, error)) { std::fprintf(stderr, "audio ir render: %s: %s\n", std::string(args[i]).c_str(), error.c_str()); return 1; }
        if (one.sample_rate != 48000) {
            std::vector<float> r;
            if (!assets::resample_bandlimited(one.samples, one.channels, one.sample_rate, 48000, r)) { std::fputs("audio ir render: a clip does not resample\n", stderr); return 1; }
            one.samples = std::move(r);
        }
        if (i > 1) clip.samples.resize(clip.samples.size() + static_cast<std::size_t>(gap * 48000) * 2, 0.0f);
        for (std::size_t f = 0; f < one.frames(); ++f) {
            float l = 0, r = 0;
            for (std::uint32_t c = 0; c < one.channels; ++c) {
                const assets::StereoShare share = assets::stereo_share(one.channels, c);
                const float s = one.samples[f * one.channels + c];
                l += one.channels == 1 ? s : s * share.left;
                r += one.channels == 1 ? s : s * share.right;
            }
            clip.samples.push_back(l);
            clip.samples.push_back(r);
        }
    }
    const double tail = num(args, "--tail", static_cast<double>(ir->frames) / 48000.0);
    const std::size_t frames = clip.frames() + static_cast<std::size_t>(tail * 48000);
    std::vector<float> dry(frames * 2, 0.0f), wet(frames * 2, 0.0f);
    for (std::size_t f = 0; f < clip.frames(); ++f) {
        const float l = clip.samples[f * clip.channels], r = clip.channels > 1 ? clip.samples[f * clip.channels + 1] : l;
        dry[f * 2] = l;
        dry[f * 2 + 1] = r;
    }
    dsp::Convolver conv;
    conv.prepare(48000, 512);
    conv.set(ir->spectra);
    const std::uint32_t latency = conv.latency_frames();
    std::vector<float> padded(dry);
    padded.resize((frames + latency) * 2, 0.0f);
    std::vector<float> rendered(padded.size(), 0.0f);
    for (std::size_t at = 0; at < frames + latency; at += 512) {
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(512, frames + latency - at));
        conv.process(padded.data() + at * 2, rendered.data() + at * 2, n);
    }
    // the convolver's latency taken off, so the room starts with the dry sound
    for (std::size_t i = 0; i < frames * 2; ++i) wet[i] = rendered[i + static_cast<std::size_t>(latency) * 2];
    float peak_dry = 0, peak_wet = 0;
    for (const float x : dry) peak_dry = std::max(peak_dry, std::fabs(x));
    for (const float x : wet) peak_wet = std::max(peak_wet, std::fabs(x));
    const float scale = peak_wet > 0 ? std::min(1.0f, 0.9f / peak_wet) : 1.0f;
    for (float& x : wet) x *= scale;
    assets::AudioClip w;
    w.sample_rate = 48000;
    w.channels = 2;
    w.samples = std::move(wet);
    if (!platform::write_file(out, assets::encode_wav(w, 16))) { std::fprintf(stderr, "audio ir render: %s does not write\n", out.c_str()); return 1; }
    if (const std::string d = arg(args, "--dry"); !d.empty()) {
        assets::AudioClip dc;
        dc.sample_rate = 48000;
        dc.channels = 2;
        dc.samples = std::move(dry);
        if (!platform::write_file(d, assets::encode_wav(dc, 16))) { std::fprintf(stderr, "audio ir render: %s does not write\n", d.c_str()); return 1; }
    }
    Object o;
    o.emplace_back("response", Value(std::string(args[0])));
    o.emplace_back("clip", Value(std::string(args[1])));
    o.emplace_back("out", Value(out));
    o.emplace_back("latency_frames", Value(static_cast<std::int64_t>(latency)));
    o.emplace_back("peak_dry", Value(static_cast<double>(peak_dry)));
    o.emplace_back("peak_wet", Value(static_cast<double>(peak_wet)));
    o.emplace_back("scale", Value(static_cast<double>(scale)));
    print(Value(std::move(o)));
    return 0;
}

}  // namespace

Value impulse_response_value(const ImpulseResponse& ir) {
    Object o;
    o.emplace_back("channels", Value(static_cast<std::int64_t>(ir.channels)));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(ir.frames)));
    o.emplace_back("seconds", Value(static_cast<double>(ir.frames) / 48000.0));
    o.emplace_back("lead_frames", Value(static_cast<std::int64_t>(ir.lead_frames)));
    o.emplace_back("latency_frames", Value(static_cast<std::int64_t>(ir.latency_frames)));
    o.emplace_back("gain", Value(static_cast<double>(ir.gain)));
    o.emplace_back("decay", bands_value(ir.band_decay));
    o.emplace_back("bytes", Value(static_cast<std::int64_t>(ir.bytes)));
    if (ir.spectra != nullptr) {
        o.emplace_back("head_partitions", Value(static_cast<std::int64_t>(ir.spectra->head_partitions)));
        o.emplace_back("tail_partitions", Value(static_cast<std::int64_t>(ir.spectra->tail_partitions)));
    }
    o.emplace_back("load_ms", Value(ir.load_ms));
    Object fb;
    fb.emplace_back("decay", Value(static_cast<double>(ir.fallback.decay)));
    fb.emplace_back("damping", Value(static_cast<double>(ir.fallback.damping)));
    fb.emplace_back("wet", Value(static_cast<double>(ir.fallback.wet)));
    o.emplace_back("fallback", Value(std::move(fb)));
    return Value(std::move(o));
}

int cmd_ir(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs("usage: jage audio ir info <file> | make <room.json> --out <wav> | render <response> <clip> --out <wav>\n", stderr); return 2; }
    const std::span<const std::string_view> rest = args.subspan(1);
    if (args[0] == "info") return cmd_ir_info(rest);
    if (args[0] == "make") return cmd_ir_make(rest);
    if (args[0] == "render") return cmd_ir_render(rest);
    std::fprintf(stderr, "audio ir: no subcommand %s\n", std::string(args[0]).c_str());
    return 2;
}

// --effect <type> --instances N [--channels C] [--seconds S]: N chains of one effect, each on its own buffer, timed per block
int cmd_effect_bench(std::span<const std::string_view> args) {
    dsp::EffectType type{};
    if (!dsp::effect_type_from_name(arg(args, "--effect"), type)) { std::fputs("audio bench: --effect names eq, compressor, echo, distortion, chorus, phaser, reverb or convolution\n", stderr); return 2; }
    const int instances = std::clamp(static_cast<int>(num(args, "--instances", 1)), 1, 256);
    const std::uint32_t channels = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(num(args, "--channels", 2)), 1, kMaxOutputChannels);
    const double seconds = std::max(0.5, num(args, "--seconds", 10));
    const std::uint32_t block = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(num(args, "--block", 256)), 16, 512);
    EffectChainDesc desc;
    EffectDesc e = default_effect(type, "fx");
    if (type == dsp::EffectType::Eq) e.values[static_cast<std::size_t>(dsp::effect_param_index(type, "bands"))] = static_cast<float>(num(args, "--bands", 8));
    if (type == dsp::EffectType::Distortion) e.values[1] = 0;
    desc.effects = {e};
    std::vector<std::shared_ptr<const ImpulseResponse>> irs(1);
    const std::string ir_file = arg(args, "--convolution");
    if (type == dsp::EffectType::Convolution) {
        irs[0] = load_impulse_response({}, 0, ir_file, 48000);
        if (irs[0] == nullptr || irs[0]->spectra == nullptr) { std::fprintf(stderr, "audio bench: --convolution: %s\n", irs[0] != nullptr ? irs[0]->error.c_str() : "names no response"); return 2; }
    }
    std::vector<std::unique_ptr<EffectChain>> chains;
    std::string error;
    for (int i = 0; i < instances; ++i) {
        auto c = std::make_unique<EffectChain>();
        if (!c->build(desc, 48000, channels, false, irs, true, error)) { std::fprintf(stderr, "audio bench: %s\n", error.c_str()); return 1; }
        chains.push_back(std::move(c));
    }
    core::Rng rng = core::Rng::stream(7, "audio.bench");
    const auto noise = [&rng](core::Rng&) { return rng.uniform_f32() * 0.6f - 0.3f; };
    std::vector<float> buf(static_cast<std::size_t>(block) * channels);
    const std::uint64_t blocks = static_cast<std::uint64_t>(seconds * 48000 / block);
    std::vector<double> per_block;
    per_block.reserve(static_cast<std::size_t>(blocks));
    std::uint64_t frame = 0;
    for (std::uint64_t b = 0; b < blocks; ++b) {
        for (float& x : buf) x = noise(rng);
        const std::int64_t t0 = platform::monotonic_ns();
        for (auto& c : chains) c->process(buf.data(), block, frame);
        per_block.push_back(static_cast<double>(platform::monotonic_ns() - t0));
        frame += block;
    }
    double total = 0;
    for (const double x : per_block) total += x;
    std::vector<double> sorted = per_block;
    std::sort(sorted.begin(), sorted.end());
    const double audio_seconds = static_cast<double>(blocks) * block / 48000.0;
    const double ns_per_second = total / audio_seconds / instances;
    Object o;
    o.emplace_back("effect", Value(std::string(dsp::effect_type_name(type))));
    o.emplace_back("instances", Value(static_cast<std::int64_t>(instances)));
    o.emplace_back("channels", Value(static_cast<std::int64_t>(channels)));
    o.emplace_back("block", Value(static_cast<std::int64_t>(block)));
    o.emplace_back("us_per_second_per_instance", Value(ns_per_second / 1000.0));
    o.emplace_back("core_percent_per_instance", Value(ns_per_second / 1e9 * 100.0));
    o.emplace_back("mean_block_us", Value(total / static_cast<double>(blocks) / 1000.0));
    o.emplace_back("slowest_block_over_mean", Value(sorted.back() / (total / static_cast<double>(blocks))));
    o.emplace_back("p99_block_over_mean", Value(sorted[sorted.size() * 99 / 100] / (total / static_cast<double>(blocks))));
    o.emplace_back("bytes_per_instance", Value(static_cast<std::int64_t>(chains.front()->bytes())));
    if (type == dsp::EffectType::Convolution && irs[0] != nullptr) {
        o.emplace_back("response", impulse_response_value(*irs[0]));
        // the slowest callback at the four device lengths: a callback shorter than the head block carries a whole block every so often
        Object callbacks;
        for (const std::uint32_t len : {64u, 128u, 256u, 512u}) {
            EffectChain c;
            if (!c.build(desc, 48000, 2, false, irs, true, error)) continue;
            std::vector<float> x(static_cast<std::size_t>(len) * 2);
            double slowest = 0, sum = 0;
            const std::uint64_t n = static_cast<std::uint64_t>(4.0 * 48000 / len);
            for (std::uint64_t k = 0; k < n; ++k) {
                for (float& v : x) v = noise(rng);
                const std::int64_t t0 = platform::monotonic_ns();
                c.process(x.data(), len, k * len);
                const double dt = static_cast<double>(platform::monotonic_ns() - t0);
                slowest = std::max(slowest, dt);
                sum += dt;
            }
            Object cb;
            cb.emplace_back("mean_us", Value(sum / static_cast<double>(n) / 1000.0));
            cb.emplace_back("slowest_us", Value(slowest / 1000.0));
            callbacks.emplace_back(std::to_string(len), Value(std::move(cb)));
        }
        o.emplace_back("callbacks", Value(std::move(callbacks)));
        std::uint64_t cb = 0, ct = 0, cs = 0;
        chains.front()->convolution_times(cb, ct, cs);
        if (cb > 0) {
            o.emplace_back("head_block_mean_us", Value(static_cast<double>(ct) / static_cast<double>(cb) / 1000.0));
            o.emplace_back("head_block_slowest_over_mean", Value(static_cast<double>(cs) / (static_cast<double>(ct) / static_cast<double>(cb))));
        }
    }
    print(Value(std::move(o)));
    return 0;
}

namespace {
bool check(bool ok, const char* what) {
    if (!ok) core::emit(core::Severity::Error, "audio", what);
    return ok;
}
}  // namespace

// A bus with every effect but convolution offline: each effect's meter moves, a live parameter swaps no chain, an added effect swaps once.
bool probe_effects() {
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    std::string error;
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    BusDesc bus;
    bus.id = "probe.fx";
    for (const dsp::EffectType t : {dsp::EffectType::Eq, dsp::EffectType::Compressor, dsp::EffectType::Echo, dsp::EffectType::Distortion, dsp::EffectType::Chorus, dsp::EffectType::Phaser, dsp::EffectType::Reverb})
        bus.effects.push_back(default_effect(t, std::string(dsp::effect_type_name(t))));
    bus.effects[0].values[static_cast<std::size_t>(dsp::effect_param_index(dsp::EffectType::Eq, "bands"))] = 2;
    (void)e.define_bus(bus);
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(48000);
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = 0.2f * std::sin(static_cast<float>(i) * 0.0654f);
    PlaybackParams p;
    p.bus = bus.id;
    p.loop = true;
    p.spatial = SpatialMode::TwoD;
    (void)e.play(make_clip(c, ClipFormat::Float32, "probe", error), p);
    for (int i = 0; i < 40; ++i) e.frame(1.0 / 60);
    bool ok = true;
    const std::vector<BusState> buses = e.buses();
    const BusState& b = buses[e.find_bus(bus.id)];
    ok &= check(b.effects.size() == 7, "the bus runs its seven effects");
    for (const EffectLevel& l : b.effects) ok &= check(l.peak > 1e-4f, "each effect's meter moves");
    const std::uint64_t swaps = e.chain_swaps();
    ok &= check(e.set_effect(e.find_bus(bus.id), "echo", "time_ms", 120, 0.2), "a live echo time is taken");
    for (int i = 0; i < 20; ++i) e.frame(1.0 / 60);
    ok &= check(e.chain_swaps() == swaps, "a live parameter swaps no chain");
    bus.effects.pop_back();
    (void)e.define_bus(bus);
    for (int i = 0; i < 3; ++i) e.frame(1.0 / 60);
    ok &= check(e.chain_swaps() == swaps + 1, "a removed effect swaps the chain once");
    e.reset();
    e.stop();
    return ok;
}

// A convolver against the direct sum: a decaying noise response through an impulse comes out as the response, one head block late.
bool probe_convolution() {
    constexpr std::uint32_t kFrames = 12000;
    std::vector<float> ir(static_cast<std::size_t>(kFrames) * 2);
    std::uint32_t seed = 99;
    for (std::size_t i = 0; i < ir.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        ir[i] = (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f) * std::exp(-static_cast<float>(i / 2) / 2000.0f) * 0.5f;
    }
    const std::shared_ptr<const dsp::IrSpectra> spectra = dsp::make_ir_spectra(ir.data(), kFrames, 2, 0, 48000);
    bool ok = check(spectra != nullptr, "the response's spectra are made");
    if (!ok) return false;
    dsp::Convolver conv;
    conv.prepare(48000, 512);
    conv.set(spectra);
    const std::uint32_t latency = conv.latency_frames();
    const std::uint32_t total = kFrames + latency + 512;
    std::vector<float> in(static_cast<std::size_t>(total) * 2, 0.0f), out(in.size(), 0.0f);
    in[0] = in[1] = 1;
    for (std::uint32_t at = 0; at < total; at += 441) {
        const std::uint32_t n = std::min<std::uint32_t>(441, total - at);
        conv.process(in.data() + static_cast<std::size_t>(at) * 2, out.data() + static_cast<std::size_t>(at) * 2, n);
    }
    double err = 0, ref = 0;
    for (std::uint32_t f = 0; f < kFrames; ++f)
        for (std::uint32_t ch = 0; ch < 2; ++ch) {
            const double want = static_cast<double>(ir[static_cast<std::size_t>(f) * 2 + ch]), got = static_cast<double>(out[static_cast<std::size_t>(f + latency) * 2 + ch]);
            err += (got - want) * (got - want);
            ref += want * want;
        }
    ok &= check(latency == dsp::kHeadBlock, "a response with no lead is one head block late");
    ok &= check(ref > 0 && std::sqrt(err / ref) < 1e-3, "the impulse comes out as the response");
    return ok;
}

}  // namespace jage::audio

JAGE_TEST_SCENE_PROBE("effects", "audio", &jage::audio::probe_effects);
JAGE_TEST_SCENE_PROBE("convolution", "audio", &jage::audio::probe_convolution);
