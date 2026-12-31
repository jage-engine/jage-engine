// The effects of one source (manual 30, "Effects on one source"): each on an AudioSource of a world against a signal computed here from
// the same source without effects, changes while it plays, and the audio thread's allocations.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "chain.hpp"
#include "internal.hpp"

namespace a = jage::audio;

namespace {
constexpr double kRate = 48000, kPi = 3.14159265358979323846;
constexpr std::size_t kLead = 9600;  // silent frames of a clip before its signal: the gains and the reverb stand by then

// a fresh offline engine per run: two runs start on the same mixer frame
a::Engine& restarted() {
    a::Engine& e = a::engine();
    if (e.running()) e.stop();
    a::EngineDesc d;
    d.device = "offline";
    std::string error;
    JAGE_CHECK(e.start(d, error));
    e.reset();
    return e;
}

// one 2D source with a clip of `mono`, the listener in a zone with a reverb, and the left output from the engine's first frame
struct Rig {
    a::Engine& e = restarted();
    jage::ecs::World world;
    jage::ecs::Entity source{};
    std::uint64_t clip = 0;
    std::vector<float> left;
    Rig(const std::vector<float>& mono, std::initializer_list<a::SourceEffect> effects, float reverb_send = 0, bool loop = false) {
        jage::scene::link_builtin_components();
        a::link_components();
        const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
        world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
        const jage::ecs::Entity zone = world.create<jage::scene::Transform, a::AudioZone>();
        world.get<jage::scene::LocalToWorld>(zone)->value = jage::scene::Mat4::identity();
        world.get<a::AudioZone>(zone)->shape = a::AudioShape::Sphere;
        world.get<a::AudioZone>(zone)->behaviours = a::kZoneReverb;
        jage::assets::AudioClip c;
        c.sample_rate = 48000;
        c.channels = 1;
        c.samples = mono;
        std::string error;
        clip = a::add_clip_handle(a::make_clip(c, a::ClipFormat::Float32, "source-effects", error));
        source = world.create<jage::scene::Transform, a::AudioSource>();
        world.get<jage::scene::LocalToWorld>(source)->value = jage::scene::Mat4::identity();
        a::AudioSource& s = *world.get<a::AudioSource>(source);
        s.clip.id = jage::scripting::api().audio_clip_asset(clip);
        s.play_on_awake = false;
        s.playing = true;
        s.loop = loop;
        s.spatial_blend = 0;
        s.reverb_send = reverb_send;
        if (effects.size() > 0) {
            JAGE_CHECK(world.add(source, jage::ecs::type_id<a::AudioSourceEffects>()));
            for (const a::SourceEffect& fx : effects) world.get<a::AudioSourceEffects>(source)->effects.push_back(fx);
        }
        a::attach_world(world);
        std::uint32_t rate = 0, channels = 0;
        JAGE_CHECK(e.start_tap([this](std::span<const float> s) { for (std::size_t i = 0; i < s.size(); i += width) left.push_back(s[i]); }, rate, channels, error));
        JAGE_CHECK(rate == 48000);
        width = channels;
    }
    ~Rig() {
        e.stop_tap();
        a::detach_world(world);
        a::release_clip_handle(clip);
        e.reset();
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            world.advance_tick();
            a::host_frame(1.0 / 60);
        }
    }
    a::SourceEffect& effect(std::size_t i) { return world.get<a::AudioSourceEffects>(source)->effects[i]; }
    std::size_t width = 2;
};

std::vector<float> rendered(const std::vector<float>& mono, std::initializer_list<a::SourceEffect> effects, int frames, float reverb_send = 0) {
    Rig r(mono, effects, reverb_send);
    r.frames(frames);
    return r.left;
}

a::SourceEffect effect(a::SourceEffectType type) {
    a::SourceEffect e;
    e.type = type;
    return e;
}

// half a second of white noise behind the lead
std::vector<float> noise() {
    std::vector<float> s(kLead + 24000, 0.0f);
    std::uint32_t x = 1;
    for (std::size_t i = kLead; i < s.size(); ++i) {
        x = x * 1664525u + 1013904223u;
        s[i] = 0.2f * static_cast<float>(static_cast<std::int32_t>(x)) / 2147483648.0f;
    }
    return s;
}

// one second of a sine of 0.25 behind the lead
std::vector<float> sine(double hz) {
    std::vector<float> s(kLead + 48000, 0.0f);
    for (std::size_t i = 0; i < 48000; ++i) s[kLead + i] = static_cast<float>(0.25 * std::sin(2 * kPi * hz * static_cast<double>(i) / kRate));
    return s;
}

// the cookbook's second-order low-pass or high-pass over `x`
std::vector<double> cookbook(const std::vector<float>& x, bool high, double hz, double q) {
    const double w = 2 * kPi * hz / kRate, cw = std::cos(w), alpha = std::sin(w) / (2 * q), a0 = 1 + alpha;
    const double b0 = (high ? 1 + cw : 1 - cw) / 2 / a0, b1 = (high ? -(1 + cw) : 1 - cw) / a0, a1 = -2 * cw / a0, a2 = (1 - alpha) / a0;
    std::vector<double> y(x.size());
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    for (std::size_t n = 0; n < x.size(); ++n) {
        const double in = static_cast<double>(x[n]);
        y[n] = b0 * in + b1 * x1 + b0 * x2 - a1 * y1 - a2 * y2;
        x2 = x1; x1 = in; y2 = y1; y1 = y[n];
    }
    return y;
}

// `got` is `want` within `limit` from frame `from` on, and the same source without the effect is far from it
void check_signal(const char* what, const std::vector<float>& got, const std::vector<double>& want, const std::vector<float>& dry, double limit, std::size_t from = 0) {
    JAGE_CHECK(got.size() == want.size() && got.size() == dry.size() && got.size() > from);
    double worst = 0, peak = 0, without = 0;
    for (std::size_t n = from; n < std::min({got.size(), want.size(), dry.size()}); ++n) {
        worst = std::max(worst, std::fabs(static_cast<double>(got[n]) - want[n]));
        peak = std::max(peak, std::fabs(want[n]));
        without = std::max(without, std::fabs(static_cast<double>(dry[n]) - want[n]));
    }
    std::printf("    %s: worst sample difference %.3g of a peak of %.3g, %.3g without the effect\n", what, worst, peak, without);
    JAGE_CHECK(worst < limit && peak > 0.02 && without > 10 * limit);
}
}  // namespace

JAGE_TEST(source_effects, a_low_pass_is_the_cookbooks) {
    const std::vector<float> clip = noise(), dry = rendered(clip, {}, 60);
    a::SourceEffect low = effect(a::SourceEffectType::LowPass);
    low.cutoff_hz = 900;
    low.resonance = 2;
    check_signal("low-pass 900 Hz, Q 2", rendered(clip, {low}, 60), cookbook(dry, false, 900, 2), dry, 1e-4);
}

JAGE_TEST(source_effects, a_high_pass_is_the_cookbooks) {
    const std::vector<float> clip = noise(), dry = rendered(clip, {}, 60);
    a::SourceEffect high = effect(a::SourceEffectType::HighPass);
    high.cutoff_hz = 2000;
    check_signal("high-pass 2000 Hz", rendered(clip, {high}, 60), cookbook(dry, true, 2000, static_cast<double>(high.resonance)), dry, 1e-4);
}

// The reverb hears the signal at the send's place at the send's share, not what the filter behind it leaves.
JAGE_TEST(source_effects, a_reverb_send_taps_its_place_in_the_chain) {
    const std::vector<float> clip = noise(), dry = rendered(clip, {}, 90), room = rendered(clip, {}, 90, 1);
    a::SourceEffect send = effect(a::SourceEffectType::ReverbSend), high = effect(a::SourceEffectType::HighPass);
    send.send = 0.5f;
    high.cutoff_hz = 4000;
    std::vector<double> want = cookbook(dry, true, 4000, static_cast<double>(high.resonance));
    double wet = 0;
    for (std::size_t n = 0; n < want.size() && n < room.size(); ++n) {
        const double reverb = static_cast<double>(room[n]) - static_cast<double>(dry[n]);
        wet = std::max(wet, std::fabs(reverb));
        want[n] += 0.5 * reverb;
    }
    std::printf("    the zone's reverb alone peaks at %.3g\n", wet);
    JAGE_CHECK(wet > 0.01);
    check_signal("send 0.5 before a high-pass", rendered(clip, {send, high}, 90, 1), want, room, 2e-4);
}

// The repeats go on after the clip's end, and the voice ends with them.
JAGE_TEST(source_effects, an_echo_repeats_after_the_clip_ended_and_the_voice_ends_with_it) {
    const std::vector<float> clip = noise(), dry = rendered(clip, {}, 240);
    a::SourceEffect echo = effect(a::SourceEffectType::Echo);
    echo.time_ms = 100;
    echo.feedback = 0.4f;
    echo.damping_hz = 4000;
    echo.mix = 0.5f;
    std::vector<double> line(dry.size()), want(dry.size());
    const double damp = 1 - std::exp(-2 * kPi * 4000 / kRate);
    double held = 0;
    for (std::size_t n = 0; n < dry.size(); ++n) {
        const double x = static_cast<double>(dry[n]), tap = n >= 4800 ? line[n - 4800] : 0.0;
        held += damp * (tap - held);
        line[n] = x + 0.4 * held;
        want[n] = 0.5 * x + 0.5 * tap;
    }
    Rig r(clip, {echo});
    r.frames(60);
    JAGE_CHECK(r.e.stats().voices == 1);  // the clip ended after 0.7 s
    r.frames(180);
    JAGE_CHECK(r.e.stats().voices == 0);
    check_signal("echo 100 ms", r.left, want, dry, 2e-4);
}

JAGE_TEST(source_effects, a_distortion_is_the_tanh_curve_over_the_clip) {
    const std::vector<float> clip = sine(100), dry = rendered(clip, {}, 75);
    a::SourceEffect dirt = effect(a::SourceEffectType::Distortion);
    dirt.drive_db = 20;
    dirt.tone_hz = 20000;
    const double gain = static_cast<double>(*std::max_element(dry.begin(), dry.end())) / 0.25;  // the voice's, behind the chain
    const std::size_t late = a::dsp::Distortion::latency_frames();
    std::vector<double> want(dry.size());
    for (std::size_t n = late; n < dry.size(); ++n) want[n] = gain * std::tanh(10 * static_cast<double>(dry[n - late]) / gain) * std::pow(10.0, -0.5);
    check_signal("distortion 20 dB on 100 Hz", rendered(clip, {dirt}, 75), want, dry, 6e-3);
}

JAGE_TEST(source_effects, a_chorus_is_two_swinging_delays) {
    const std::vector<float> clip = sine(300), dry = rendered(clip, {}, 70);
    a::SourceEffect chorus = effect(a::SourceEffectType::Chorus);
    chorus.rate_hz = 2;
    chorus.depth_ms = 3;
    chorus.delay_ms = 12;
    const auto first = static_cast<std::size_t>(std::find_if(dry.begin(), dry.end(), [](float x) { return x != 0; }) - dry.begin());
    JAGE_CHECK(first > kLead && first < dry.size());
    if (first <= kLead) return;
    const std::size_t begin = first - 1, start = begin - kLead;  // the sine's zero, and the voice's first frame, where the oscillator starts
    const double level = static_cast<double>(*std::max_element(dry.begin(), dry.end()));
    std::vector<double> want(dry.size());
    for (std::size_t n = begin + 800; n < want.size(); ++n) {
        const double swing = 144 * std::sin(2 * kPi * 2 * static_cast<double>(n - start) / kRate);
        for (const double delay : {576 + swing, 576 - swing}) want[n] += 0.5 * level * std::sin(2 * kPi * 300 * (static_cast<double>(n - begin) - delay) / kRate);
    }
    const std::vector<float> got = rendered(clip, {chorus}, 70);
    check_signal("chorus 12 ms, 3 ms at 2 Hz", got, want, dry, 3e-4, begin + 800);
}

// A resonant filter is heard out: its ring falls to nothing instead of ending with the clip.
JAGE_TEST(source_effects, a_resonant_filter_rings_out_before_the_voice_ends) {
    std::vector<float> clip = sine(300);
    for (float& x : clip) x *= 0.04f;
    a::SourceEffect low = effect(a::SourceEffectType::LowPass);
    low.cutoff_hz = 300;
    low.resonance = 18;
    Rig r(clip, {low});
    r.frames(120);
    JAGE_CHECK(r.e.stats().voices == 0);
    float peak = 0, end = 0;
    std::size_t last = 0;
    for (std::size_t n = 0; n < r.left.size(); ++n) {
        peak = std::max(peak, std::fabs(r.left[n]));
        if (r.left[n] != 0) last = n;
    }
    for (std::size_t n = last - std::min<std::size_t>(last, 160); n <= last && n < r.left.size(); ++n) end = std::max(end, std::fabs(r.left[n]));
    const double rung = (static_cast<double>(last) - static_cast<double>(clip.size())) / kRate;
    std::printf("    a tone at the corner, Q 18: peak %.4f, the last period before silence %.2g, %.3f s behind the clip\n", static_cast<double>(peak), static_cast<double>(end), rung);
    JAGE_CHECK(peak > 0.05f && end < 0.002f * peak && rung > 0.1);
}

// Values, an added effect and the removed component each reach the playing voice, which runs on: no step above the tone's own.
JAGE_TEST(source_effects, changes_while_it_plays_make_no_click) {
    std::vector<float> tone(48000);
    for (std::size_t i = 0; i < tone.size(); ++i) tone[i] = static_cast<float>(0.25 * std::sin(2 * kPi * 300 * static_cast<double>(i) / kRate));
    std::vector<float> dry;
    {
        Rig plain(tone, {}, 0, true);
        plain.frames(72);
        dry = plain.left;
    }
    a::SourceEffect low = effect(a::SourceEffectType::LowPass);
    low.cutoff_hz = 8000;
    Rig r(tone, {low}, 0, true);
    const auto rms = [](const std::vector<float>& x, std::size_t from, std::size_t to) {
        double sum = 0;
        for (std::size_t i = from; i < to; ++i) sum += static_cast<double>(x[i]) * static_cast<double>(x[i]);
        return std::sqrt(sum / static_cast<double>(to - from));
    };
    r.frames(12);
    r.effect(0).cutoff_hz = 300;
    r.frames(12);
    const std::size_t end = r.left.size();
    const double level = rms(r.left, end - 4800, end) / rms(dry, end - 4800, end);
    JAGE_CHECK(std::fabs(level - 0.7071) < 0.007);  // the corner's level
    a::SourceEffect echo = effect(a::SourceEffectType::Echo);
    echo.mix = 0.5f;
    echo.time_ms = 105;
    r.world.get<a::AudioSourceEffects>(r.source)->effects.push_back(echo);
    r.frames(18);
    r.effect(1).time_ms = 52;
    r.effect(1).mix = 0.9f;
    r.frames(12);
    r.world.remove(r.source, jage::ecs::type_id<a::AudioSourceEffects>());
    r.frames(18);
    JAGE_CHECK(r.e.stats().voices == 1 && r.left.size() == dry.size());
    double step = 0, apart = 0;
    for (std::size_t i = 1; i < r.left.size(); ++i) step = std::max(step, std::fabs(static_cast<double>(r.left[i]) - static_cast<double>(r.left[i - 1])));
    for (std::size_t i = dry.size() - 9600; i < dry.size(); ++i) apart = std::max(apart, std::fabs(static_cast<double>(r.left[i]) - static_cast<double>(dry[i])));
    // the tone's own step at the echo's loudest, and a crossfade across the shortest block between two opposite signals
    const double peak = static_cast<double>(*std::max_element(dry.begin(), dry.end()));
    const double bound = 1.4 * peak * 2 * kPi * 300 / kRate + 2.4 * peak / 256;
    std::printf("    level at the corner %.4f, largest step %.4f (bound %.4f, peak %.3f), after the chain's end %.2g from the plain voice\n", level, step, bound, peak, apart);
    JAGE_CHECK(step < bound && apart < 1e-5);
}

// A ninth effect is never heard, which is said once.
JAGE_TEST(source_effects, a_ninth_effect_is_said_once) {
    struct Said {
        int count = 0;
        void* user = nullptr;
        jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    } said;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        auto& s = *static_cast<Said*>(to);
        if (d.severity == jage::core::Severity::Warning && d.message.find("9 effects, of which the first 8 apply") != std::string_view::npos) ++s.count;
        if (s.before != nullptr) s.before(d, s.user);
    }, &said);
    {
        const a::SourceEffect low = effect(a::SourceEffectType::LowPass);
        Rig r(noise(), {low, low, low, low, low, low, low, low, low});
        r.frames(3);
        r.effect(8).cutoff_hz = 500;
        r.frames(3);
        JAGE_CHECK(r.e.stats().voices == 1);
    }
    jage::core::replace_diagnostic_sink(said.before, said.user);
    JAGE_CHECK(said.count == 1);
}

// The audio thread takes a voice's chain, runs it, swaps it and lets it ring out without an allocation.
JAGE_TEST(source_effects, the_audio_thread_allocates_nothing) {
    a::Mixer m(48000, 2);
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples = noise();
    std::string error;
    const a::ClipRef clip = a::make_clip(c, a::ClipFormat::Float32, "steady", error);
    const auto chain = [&](std::initializer_list<a::SourceEffect> effects) {
        a::AudioSourceEffects component;
        for (const a::SourceEffect& e : effects) component.effects.push_back(e);
        a::EffectChainDesc desc;
        a::source_effects(component, desc.effects);
        auto made = std::make_unique<a::EffectChain>();
        JAGE_CHECK(made->build(desc, 48000, 1, false, {}, true, error));
        a::Command take;
        take.type = a::CommandType::Chain;
        take.generation = 1;
        take.chain = {2, 0, made.release(), -1};
        return take;
    };
    const a::Command first = chain({effect(a::SourceEffectType::LowPass), effect(a::SourceEffectType::Echo)});
    const a::Command second = chain({effect(a::SourceEffectType::Chorus), effect(a::SourceEffectType::Distortion), effect(a::SourceEffectType::ReverbSend)});
    a::Command start;
    start.type = a::CommandType::Start;
    start.generation = 1;
    start.start = {clip.get(), nullptr, 0, 0, false, false, false, 0, 1, false, 0, a::VoiceCurve::none(), a::VoiceCurve::none()};
    a::Command params;
    params.type = a::CommandType::Params;
    params.generation = 1;
    params.params.gains[0][0] = params.params.gains[0][1] = 1;
    params.params.step = 1;
    params.params.shadow_hz[0] = params.params.shadow_hz[1] = 20000;
    std::vector<float> out(512 * 2);
    float loudest = 0;
    jage::test_alloc::start();
    bool pushed = m.commands.push(first) && m.commands.push(start) && m.commands.push(params);
    for (int b = 0; b < 200; ++b) {
        if (b == 40) pushed = m.commands.push(second) && pushed;
        m.render(out.data(), 512, 0);
        for (const float x : out) loudest = std::max(loudest, std::fabs(x));
    }
    const std::uint64_t allocations = jage::test_alloc::stop().thread_count;
    a::EffectChain* gone = nullptr;
    int freed = 0;
    while (m.retired.pop(gone)) { delete gone; ++freed; }
    std::printf("    %llu allocations, %d chains given back\n", static_cast<unsigned long long>(allocations), freed);
    JAGE_CHECK(pushed && loudest > 0.05f && freed == 2 && m.fb[0].ended.load() == 1);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
    else std::printf("    %s: the allocation assertion skipped\n", jage::test_alloc::not_counted());
}
