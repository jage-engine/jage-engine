// The audio subsystem's acceptance (manual chapter 30): one test per line.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <vector>

#include "jage/audio/voice.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "director.hpp"
#include "internal.hpp"

#if defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#endif
#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace a = jage::audio;
namespace p = jage::platform;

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

jage::assets::AudioClip pcm(std::uint32_t rate, std::size_t frames, float (*fn)(std::size_t)) {
    jage::assets::AudioClip c;
    c.sample_rate = rate;
    c.channels = 1;
    c.samples.resize(frames);
    for (std::size_t i = 0; i < frames; ++i) c.samples[i] = fn(i);
    return c;
}

bool read_capture(const std::string& path, jage::assets::AudioClip& out) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    return p::read_file(path, bytes) && jage::assets::decode_wav(bytes, out, error);
}

}  // namespace

JAGE_TEST(mixer, a_clip_renders_sample_exact_at_unit_pitch) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 4800, [](std::size_t i) { return 0.4f * std::sin(static_cast<float>(i) * 0.031f); }), a::ClipFormat::Float32, "ramp", error);
    const jage::test::TempDir wav_tmp_1("audio-exact");
    const std::string wav = wav_tmp_1.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    (void)e.play(clip, params);
    e.frame(0.2);
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    JAGE_CHECK(out.channels == 2 && out.frames() >= 4800);
    double worst = 0;
    for (std::size_t i = 0; i < 4800 && i < out.frames(); ++i)
        for (int c = 0; c < 2; ++c) worst = std::max(worst, std::fabs(static_cast<double>(out.samples[i * 2 + static_cast<std::size_t>(c)]) - 0.4 * std::sin(static_cast<double>(i) * 0.031)));
    JAGE_CHECK(worst < 2.0 / 32767);  // both channels carry the clip itself, to the 16-bit capture's step
    (void)p::remove_file(wav);
}

// Muting a bus frees the mixer slot and decoder while the voice clock keeps running.
JAGE_TEST(mixer, voices_at_gain_0_hold_no_mixer_voice_and_return_at_their_clock) {
    a::Engine& e = offline();
    e.set_max_voices(16);
    a::BusDesc sfx;
    sfx.id = "sfx";
    (void)e.define_bus(sfx);
    e.set_user_volume("sfx", 0);
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 8 * 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Float32, "eight", error);
    a::PlaybackParams p;
    p.spatial = a::SpatialMode::TwoD;
    p.bus = "sfx";
    std::vector<a::VoiceHandle> voices;
    for (int i = 0; i < 10; ++i) {
        p.loop = i >= 8;
        voices.push_back(e.play(clip, p));
    }
    a::Stats st = e.stats();
    std::printf("ten voices played on a bus at user volume 0: real %d, virtual %d, silent %d\n", st.real, st.virtualized, st.silent);
    JAGE_CHECK(st.real == 0 && st.virtualized == 10 && st.silent == 10);
    jage::test_alloc::start();
    for (int i = 0; i < 300; ++i) e.frame(1.0 / 600);
    const std::uint64_t steady = jage::test_alloc::stop().count;
    e.set_user_volume("sfx", 1);
    jage::test_alloc::start();
    e.frame(1.0 / 60);
    const std::uint64_t returning = jage::test_alloc::stop().count;
    st = e.stats();
    e.frame(1.0 / 60);
    double worst = 0;
    for (const a::VoiceHandle v : voices) worst = std::max(worst, std::fabs(e.voice(v).time - (0.5 + 2.0 / 60)));
    std::printf("volume 1: real %d after one frame, clocks at most %.4f s from 0.5333 s; allocations: %llu in 300 parked frames, %llu in the return\n", st.real, worst,
                static_cast<unsigned long long>(steady), static_cast<unsigned long long>(returning));
    JAGE_CHECK(st.real == 10 && worst <= 256.0 / 48000 + 1.0 / 60);
    if (jage::test_alloc::counts()) JAGE_CHECK(steady == 0 && returning == 0);
    else std::printf("    %s: the allocation assertion skipped\n", jage::test_alloc::not_counted());
    // a 1 s one-shot played at volume 0 ends when its clip would have
    e.set_user_volume("sfx", 0);
    const a::ClipRef second = a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Float32, "one", error);
    p.loop = false;
    const a::VoiceHandle shot = e.play(second, p);
    JAGE_CHECK(e.active(shot) && !e.voice(shot).real);
    for (int i = 0; i < 120; ++i) e.frame(1.0 / 60);
    std::printf("the 1 s one-shot after 2 s: active %d, voices %d\n", e.active(shot) ? 1 : 0, e.stats().voices);
    JAGE_CHECK(!e.active(shot) && e.stats().voices == 10);
    e.set_max_voices(e.desc().max_voices);
}

// Rule (manual 30): a voice that falls silent keeps its mixer voice for the hold of 0.1 s; a bus at 0 stops triggering its ducks.
JAGE_TEST(mixer, a_voice_that_falls_silent_keeps_its_mixer_voice_for_the_hold_and_a_muted_bus_stops_ducking) {
    a::Engine& e = offline();
    a::BusDesc music, voice;
    music.id = "music";
    voice.id = "voice";
    voice.ducks.push_back(a::DuckRule{"music", 0.3f, 0, 0.2f, 0.3f});
    (void)e.define_bus(music);
    const a::BusId bus = e.define_bus(voice);
    std::string error;
    a::PlaybackParams p;
    p.spatial = a::SpatialMode::TwoD;
    p.bus = "voice";
    p.loop = true;
    (void)e.play(a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Float32, "talk", error), p);
    const auto duck = [&] { for (const a::BusState& b : e.buses()) if (b.id == "music") return b.duck_gain; return -1.0f; };
    e.frame(0.05);
    e.frame(0.05);
    JAGE_CHECK(e.stats().real == 1 && duck() == 0.3f);
    e.set_bus_mute(bus, true);
    for (int i = 0; i < 4; ++i) e.frame(0.02);
    const int during = e.stats().real;
    for (int i = 0; i < 3; ++i) e.frame(0.02);
    const int after = e.stats().real;
    for (int i = 0; i < 30; ++i) e.frame(0.02);
    std::printf("muted: real %d after 0.08 s, %d after 0.14 s; the music's duck %g after 0.74 s\n", during, after, static_cast<double>(duck()));
    JAGE_CHECK(during == 1 && after == 0 && duck() == 1.0f);
    e.set_bus_mute(bus, false);
    e.frame(0.02);
    JAGE_CHECK(e.stats().real == 1);
}

// Bug: a voice that came back from distance or the budget, or a seek, started on its clip's sample there: a step heard as a click.
JAGE_TEST(mixer, a_voice_that_returns_mid_clip_rises_over_128_frames) {
    a::Engine& e = offline();
    std::string error;
    // a constant of 0.5: every step between two output samples is the voice's own fade or rise
    const a::ClipRef dc = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.5f; }), a::ClipFormat::Float32, "dc", error);
    a::Listener l;
    e.set_listener(l, true);
    a::PlaybackParams p;
    p.loop = true;
    p.spatial_blend = 1;
    p.max_distance = 10;
    p.rolloff = a::Rolloff::Linear;
    a::PlayOptions far;
    far.position = {0, 0, -100};
    const a::VoiceHandle v = e.play(dc, p, far);
    e.frame(0.1);
    JAGE_CHECK(e.active(v) && !e.voice(v).real);
    const jage::test::TempDir wav_tmp_2("audio-rise");
    const std::string wav = wav_tmp_2.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    e.frame(0.05);
    e.set_position(v, {0, 0, -2});
    e.frame(0.05);
    e.frame(0.05);
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    float step = 0, level = 0;
    for (std::size_t i = out.channels; i < out.samples.size(); ++i) {
        step = std::max(step, std::fabs(out.samples[i] - out.samples[i - out.channels]));
        level = std::max(level, std::fabs(out.samples[i]));
    }
    std::printf("a far loop back in range at %.4f: the largest step between two samples %.5f (the rise's %.5f)\n", static_cast<double>(level), static_cast<double>(step), static_cast<double>(level) / 128);
    JAGE_CHECK(level > 0.1f && step <= level / 128 + 2.0f / 32767);
    // a first play at frame 0 keeps its attack: its first sample is its full value
    e.stop_all();
    e.frame(0.05);
    const jage::test::TempDir first_tmp_3("audio-attack");
    const std::string first = first_tmp_3.child("file.wav");
    JAGE_CHECK(e.start_capture(first, error));
    a::PlaybackParams flat;
    flat.spatial = a::SpatialMode::TwoD;
    (void)e.play(dc, flat);
    e.frame(0.05);
    e.stop_capture();
    JAGE_CHECK(read_capture(first, out));
    std::size_t at = 0;
    while (at < out.samples.size() && out.samples[at] == 0.0f) ++at;
    JAGE_CHECK(at + 2 * out.channels < out.samples.size() && out.samples[at] == out.samples[at + 2 * out.channels]);
}

// Bug: the clock of a parked voice ran under the listener's pause and ignored a play's delay.
JAGE_TEST(mixer, a_parked_voice_waits_under_a_pause_and_for_its_delay) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Float32, "wait", error);
    a::Listener l;
    e.set_listener(l, true);
    a::PlaybackParams p;
    p.loop = true;
    p.max_distance = 10;
    a::PlayOptions far;
    far.position = {0, 0, -100};
    const a::VoiceHandle paused = e.play(clip, p, far);
    e.set_paused(true);
    for (int i = 0; i < 30; ++i) e.frame(0.05);  // 1.5 s: a running clock would stand at 0.5 s of the 1 s loop
    const double under_pause = e.voice(paused).time;
    e.set_paused(false);
    e.stop(paused);
    far.delay = 0.5;
    const a::VoiceHandle delayed = e.play(clip, p, far);
    for (int i = 0; i < 8; ++i) e.frame(0.05);
    const double waiting = e.voice(delayed).time;
    std::printf("a parked loop: %.3f s into its clip after 1.5 s of pause, %.3f s after 0.4 s of a 0.5 s delay\n", under_pause, waiting);
    JAGE_CHECK(e.active(paused) == false && under_pause == 0 && waiting == 0);
}

// Rule (manual 30): a parked voice's clock stands under a host's hold as the mixer holds a pausable voice, and returns there.
JAGE_TEST(mixer, a_parked_voice_stands_under_a_hosts_hold_and_returns_at_its_clock) {
    a::Engine& e = offline();
    a::BusDesc sfx;
    sfx.id = "sfx";
    (void)e.define_bus(sfx);
    e.set_user_volume("sfx", 0);
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 8 * 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Float32, "held", error);
    a::PlaybackParams p;
    p.spatial = a::SpatialMode::TwoD;
    p.bus = "sfx";
    p.loop = true;
    const a::VoiceHandle v = e.play(clip, p);
    for (int i = 0; i < 4; ++i) e.frame(0.05);
    const double before = e.voice(v).time;
    e.hold(a::HoldReason::Splash, true);
    for (int i = 0; i < 30; ++i) e.frame(0.05);  // 1.5 s: a running clock would stand at 1.7 s
    const double held = e.voice(v).time;
    e.hold(a::HoldReason::Splash, false);
    for (int i = 0; i < 4; ++i) e.frame(0.05);
    const double released = e.voice(v).time;
    e.set_user_volume("sfx", 1);
    e.frame(1.0 / 60);
    const bool real = e.voice(v).real;
    e.frame(1.0 / 60);
    const double back = e.voice(v).time;
    std::printf("a parked loop at gain 0: %.4f s before the hold, %.4f s after 1.5 s held, %.4f s 0.2 s after the release; real %d at volume 1, at %.4f s (expected 0.4333)\n", before, held, released,
                real ? 1 : 0, back);
    JAGE_CHECK(std::fabs(before - 0.2) < 1e-9 && held == before && std::fabs(released - 0.4) < 1e-9);
    JAGE_CHECK(real && std::fabs(back - (0.4 + 2.0 / 60)) <= 256.0 / 48000 + 1.0 / 60);
}

JAGE_TEST(mixer, a_tap_reads_the_master_output_beside_the_wav_capture) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 4800, [](std::size_t i) { return 0.4f * std::sin(static_cast<float>(i) * 0.031f); }), a::ClipFormat::Float32, "tap", error);
    std::vector<float> tapped;
    std::uint32_t rate = 0, channels = 0;
    JAGE_CHECK(e.start_tap([&](std::span<const float> s) { tapped.insert(tapped.end(), s.begin(), s.end()); }, rate, channels, error));
    JAGE_CHECK(!e.start_tap([](std::span<const float>) {}, rate, channels, error));  // one tap at a time
    const jage::test::TempDir wav_tmp_4("audio-tap");
    const std::string wav = wav_tmp_4.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    (void)e.play(clip, params);
    e.frame(0.2);
    e.stop_capture();
    e.frame(0.05);
    e.stop_tap();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out) && rate == 48000 && channels == 2);
    JAGE_CHECK(tapped.size() >= out.samples.size() && out.frames() >= 4800);
    double worst = 0;
    for (std::size_t i = 0; i < 4800 * 2 && i < tapped.size(); ++i) worst = std::max(worst, std::fabs(static_cast<double>(tapped[i]) - static_cast<double>(out.samples[i])));
    JAGE_CHECK(worst < 2.0 / 32767);  // the WAV is the tapped floats at 16 bits
    (void)p::remove_file(wav);
}

JAGE_TEST(mixer, real_voice_budget_virtualises_the_least_audible) {
    a::Engine& e = offline();
    e.set_real_voices(2);
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.1f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Adpcm, "loop", error);
    e.set_listener(a::Listener{}, true);
    a::PlaybackParams params;
    params.loop = true;
    params.max_distance = 100;
    std::vector<a::VoiceHandle> v;
    for (int i = 0; i < 4; ++i) {
        a::PlayOptions o;
        o.position = {static_cast<float>(1 + i * 10), 0, 0};
        v.push_back(e.play(clip, params, o));
    }
    e.frame(0.1);
    JAGE_CHECK(e.stats().real == 2 && e.stats().virtualized == 2);
    JAGE_CHECK(e.voice(v[0]).real && e.voice(v[1]).real && !e.voice(v[3]).real);  // the nearest hold the mixer voices
    e.stop(v[0]);
    e.frame(0.1);
    JAGE_CHECK(e.voice(v[2]).real && !e.voice(v[3]).real);  // a freed voice goes to the next most audible
}

JAGE_TEST(spatial, panning_distance_doppler_and_the_head_model) {
    a::Listener l;
    const a::PanGains right = a::pan(a::listener_local(l, {5, 0, 0}), 2, 0);
    JAGE_CHECK(right.g[1] > 0.99f && right.g[0] < 0.01f);
    const a::PanGains ahead = a::pan(a::listener_local(l, {0, 0, -5}), 2, 0);
    JAGE_CHECK(std::fabs(ahead.g[0] - ahead.g[1]) < 1e-5f && std::fabs(ahead.g[0] * ahead.g[0] + ahead.g[1] * ahead.g[1] - 1) < 1e-4f);  // equal power
    const a::PanGains surround = a::pan(a::listener_local(l, {0, 0, 5}), 6, 0);
    JAGE_CHECK(surround.g[4] > 0.5f && surround.g[5] > 0.5f && surround.g[3] == 0);  // behind: the surround pair, never the LFE
    JAGE_CHECK(std::fabs(a::distance_gain(a::Rolloff::Logarithmic, 4, 1, 25) - 0.25f) < 1e-6f);
    JAGE_CHECK(std::fabs(a::distance_gain(a::Rolloff::Linear, 13, 1, 25) - 0.5f) < 1e-6f);
    // a source closing in at 34.3 m/s rises by a tenth of the speed of sound
    JAGE_CHECK(std::fabs(a::doppler_factor(l, {0, 0, -100}, {0, 0, 34.3f}, 1) - 1.0f / 0.9f) < 1e-4f);
    JAGE_CHECK(a::doppler_factor(l, {0, 0, -100}, {0, 0, -34.3f}, 1) < 1);
    const a::Binaural b = a::binaural(a::listener_local(l, {5, 0, 0}));
    JAGE_CHECK(std::fabs(b.delay_left - a::kHeadRadius / a::kSpeedOfSound * (1.5707963f + 1)) < 1e-6f && b.delay_right == 0);  // Woodworth at 90 degrees
    JAGE_CHECK(b.shadow_left_hz < 2000 && b.shadow_right_hz > 19000);
}

namespace {
void wait_for_streams(a::Engine& e) {
    const jage::test::HangDeadline wait;
    for (const auto& slot : e.impl().slots) {
        if (slot.stream == nullptr) continue;
        while (slot.stream->priming.load() && wait.open()) p::sleep_ns(1'000'000);
        JAGE_CHECK(!slot.stream->priming.load());
    }
}
}  // namespace

JAGE_TEST(streaming, a_held_streamer_leaves_the_attack_and_the_clock_untouched) {
    a::Engine e;
    a::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    JAGE_CHECK(e.start(desc, error));
    const auto clip = a::make_clip(pcm(48000, 48000, [](std::size_t i) {
        return i < 480 ? 0.6f * std::sin(static_cast<float>(i) * 0.15f) : 0.0f;
    }), a::ClipFormat::Opus, "attack", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    jage::core::reset_frame_load_waits();
    e.impl().streamer->hold_for_test.store(true);
    const auto voice = e.play(clip, params);
    const auto before = e.stats().stream_underruns;
    {
        const jage::core::FrameThread on_frame("audio stream test");
        e.frame(0.02);
    }
    JAGE_CHECK(jage::core::frame_load_waits().count == 0);
    JAGE_CHECK(voice.valid() && e.active(voice) && e.voice(voice).time == 0 && e.buses()[0].meter.peak == 0);
    JAGE_CHECK(e.stats().stream_underruns == before);
    for (const auto& slot : e.impl().slots) if (slot.stream != nullptr) JAGE_CHECK(slot.stream->written.load() == 0);
    e.impl().streamer->hold_for_test.store(false);
    wait_for_streams(e);
    e.frame(0.005);
    JAGE_CHECK(e.buses()[0].meter.peak > 0.1f && std::fabs(e.voice(voice).time - 0.005) < 2.0 / 48000);
    e.stop_all();
    e.frame(0.01);
}

JAGE_TEST(streaming, offline_pull_finishes_even_if_the_worker_cannot_supply_a_clip) {
    std::string error;
    const auto clip = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.1f; }), a::ClipFormat::Opus, "offline", error);
    for (bool stop : {false, true}) {
        a::Streamer streamer;
        streamer.hold_for_test.store(true);
        a::Stream* stream = streamer.open(clip, 0, false);
        JAGE_CHECK(stream != nullptr);
        if (!stream) return;
        if (stop) streamer.stop();
        jage::core::reset_frame_load_waits();
        {
            const jage::core::FrameThread on_frame("offline test");
            streamer.wait_offline();
        }
        const auto waits = jage::core::frame_load_waits();
        JAGE_CHECK(stop ? waits.count == 0 : waits.count == 1 && waits.longest.find("offline audio stream") != std::string::npos);
        JAGE_CHECK(!stream->priming.load() && stream->end.load() == 0 && stream->written.load() == 0);
        streamer.close(stream);
    }
}

JAGE_TEST(streaming, offline_pull_finishes_when_the_decoder_cannot_open) {
    auto clip = std::make_shared<a::Clip>();
    clip->info.name = "bad channels";
    clip->info.channels = 3;
    clip->info.format = a::ClipFormat::Opus;
    a::Streamer streamer;
    a::Stream* stream = streamer.open(clip, 0, false);
    JAGE_CHECK(stream != nullptr);
    if (!stream) return;
    streamer.wait_offline();
    JAGE_CHECK(!stream->priming.load() && stream->end.load() == 0 && stream->decoder == nullptr);
    streamer.close(stream);
}

JAGE_TEST(streaming, stopping_the_engine_mid_stream_is_silent) {
    a::Engine& e = offline();
    std::string error;
    const auto clip = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.1f; }), a::ClipFormat::Opus, "mid-stream", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    const auto voice = e.play(clip, params);
    e.frame(0.1);
    const auto playing = e.voice(voice);
    JAGE_CHECK(playing.real && playing.time > 0 && playing.time < playing.length && e.stats().streams == 1);
    const auto before = jage::core::diagnostic_counts();
    e.stop();
    const auto after = jage::core::diagnostic_counts();
    JAGE_CHECK(after.trace == before.trace && after.info == before.info && after.warning == before.warning && after.error == before.error);
}

JAGE_TEST(streaming, opus_streams_to_its_end_without_underruns) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 2 * 3.14159265f * 330 / 48000); }), a::ClipFormat::Opus, "music", error);
    JAGE_CHECK(clip != nullptr && a::clip_info(*clip).streamed());
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    // the ring never ran dry, which a starved streamer thread decides: a miss plays the whole clip again
    const auto stream = [&] {
        const a::VoiceHandle v = e.play(clip, params);
        const int opened = e.stats().streams;
        JAGE_CHECK(opened == 1);
        const std::uint64_t before = e.stats().stream_underruns;
        float loudest = 0;
        for (const jage::test::HangDeadline playing; e.active(v) && playing.open();) {  // a clip of one second ends in 60 frames
            e.frame(1.0 / 60);
            loudest = std::max(loudest, e.buses()[0].meter.rms);
            p::sleep_ns(16'666'667);  // real time: the streamer has a frame's time to refill, as on a device
        }
        if (e.active(v)) std::printf("    the deadline passed waiting for the stream's end\n");
        const std::uint64_t underruns = e.stats().stream_underruns - before;
        std::printf("    streams at play %d, peak block RMS %.4f, %llu underruns\n", opened, static_cast<double>(loudest), static_cast<unsigned long long>(underruns));
        JAGE_CHECK(!e.active(v));                                 // the stream ended with its clip
        JAGE_CHECK(loudest > 0.19f && loudest < 0.23f);           // the decoded tone's RMS of 0.212
        // the streamer closes it on its own thread: frames until it has, a hang aside
        const jage::test::HangDeadline wait;
        do {
            e.frame(0.05);
            p::sleep_ns(50'000'000);
        } while (e.stats().streams != 0 && wait.open());
        JAGE_CHECK(e.stats().streams == 0);                       // the stream was closed
        return underruns;
    };
    jage::test::timing_holds("audio.streaming underruns", "none", [&] {
        const std::uint64_t underruns = stream();
        return jage::test::TimingMeasure{underruns == 0, std::to_string(underruns) + " underruns"};
    });
}

JAGE_TEST(streaming, a_stream_ends_after_its_length_however_fast_or_long_the_frames_are) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(96000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 2 * 3.14159265f * 330 / 48000); }), a::ClipFormat::Opus, "speech", error);
    JAGE_CHECK(clip != nullptr && a::clip_info(*clip).streamed());
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    for (const double frame : {1.0 / 60, 1.0}) {
        const std::uint64_t before = e.stats().stream_underruns;
        const a::VoiceHandle v = e.play(clip, params);
        double played = 0;
        while (e.active(v) && played < 20) { e.frame(frame); played += frame; }
        std::printf("    frames of %.4f s without a pause: a clip of 2 s ended after %.3f s, %llu underruns\n", frame, played, static_cast<unsigned long long>(e.stats().stream_underruns - before));
        JAGE_CHECK(!e.active(v) && played < 2 + 2.5 * frame && e.stats().stream_underruns == before);
    }
}

JAGE_TEST(streaming, a_seek_and_two_returns_keep_the_clock_before_the_first_block) {
    for (const auto format : {a::ClipFormat::Opus, a::ClipFormat::Pcm16}) {
        a::Engine& e = offline();
        e.set_listener(a::Listener{});
        std::string error;
        const auto clip = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.1f; }), format, "clock", error);
        JAGE_CHECK(clip != nullptr);
        a::PlaybackParams params;
        params.spatial = a::SpatialMode::ThreeD;
        params.loop = true;
        params.max_distance = 10;
        const auto voice = e.play(clip, params);
        e.frame(0.02);
        e.seek(voice, 0.4);
        constexpr double tolerance = 2.0 / 48000;
        JAGE_CHECK(e.voice(voice).real && std::fabs(e.voice(voice).time - 0.4) <= tolerance);
        for (int pass = 0; pass < 2; ++pass) {
            e.set_position(voice, {0, 0, -100});
            e.frame(0);
            JAGE_CHECK(e.voice(voice).virtualized && std::fabs(e.voice(voice).time - 0.4) <= tolerance);
            e.set_position(voice, {0, 0, -2});
            e.frame(0);
            JAGE_CHECK(e.voice(voice).real && std::fabs(e.voice(voice).time - 0.4) <= tolerance);
        }
        wait_for_streams(e);
        e.frame(0.01);
        JAGE_CHECK(std::fabs(e.voice(voice).time - 0.41) <= tolerance);
        e.stop_all();
        e.frame(0.02);
    }
}

// Streamed voices at gain 0 give their streams back and return four a frame, each at its clock (manual 30, "Voices at gain 0").
JAGE_TEST(streaming, streamed_voices_at_gain_0_close_their_streams_and_return_four_a_frame) {
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Opus, "loop", error);
    JAGE_CHECK(clip != nullptr && a::clip_info(*clip).streamed());
    const double length = clip != nullptr ? a::clip_info(*clip).seconds() : 1.0;
    // the counts are the director's and asserted on every run; the closes and the clocks are the streamer thread's pace
    const auto run = [&] {
        a::Engine& e = offline();
        a::BusDesc bus;
        bus.id = "streams";
        (void)e.define_bus(bus);
        a::PlaybackParams params;
        params.spatial = a::SpatialMode::TwoD;
        params.loop = true;
        params.bus = "streams";
        std::vector<a::VoiceHandle> voices;
        for (int i = 0; i < 6; ++i) voices.push_back(e.play(clip, params));
        wait_for_streams(e);
        double t = 0;
        // real time, as on a device: the streamer refills its rings and closes streams on its own thread
        const auto frame = [&](double dt) {
            e.frame(dt);
            t += dt;
            p::sleep_ns(static_cast<std::int64_t>(dt * 1e9));
        };
        for (int i = 0; i < 4; ++i) frame(0.05);
        const a::Stats playing = e.stats();
        e.set_user_volume("streams", 0);
        for (int i = 0; i < 4; ++i) frame(0.05);
        for (int i = 0; i < 40 && e.stats().streams != 0; ++i) frame(0.05);  // a hang guard: the closes are the streamer's
        const a::Stats parked = e.stats();
        e.set_user_volume("streams", 1);
        frame(1.0 / 60);
        const a::Stats one = e.stats();
        wait_for_streams(e);
        frame(1.0 / 60);
        const a::Stats two = e.stats();
        // the distance on the loop's circle, so a clock that wrapped and one that did not compare right
        double worst = 0;
        for (const a::VoiceHandle v : voices) {
            const double d = std::fmod(std::fabs(e.voice(v).time - t), length);
            worst = std::max(worst, std::min(d, length - d));
        }
        std::printf("six Opus loops: real %d and %d streams playing; at user volume 0 real %d, %d streams; back at 1: real %d after one frame, %d after two; clocks at most %.4f s from %.4f s\n",
                    playing.real, playing.streams, parked.real, parked.streams, one.real, two.real, worst, std::fmod(t, length));
        JAGE_CHECK(playing.real == 6 && playing.streams == 6);
        JAGE_CHECK(parked.real == 0 && parked.silent == 6);
        JAGE_CHECK(one.real == 4 && two.real == 6 && two.streams == 6);
        e.stop_all();
        e.frame(0.05);
        // within a block: the two that waited a frame kept their clocks running
        return jage::test::TimingMeasure{parked.streams == 0 && worst <= 256.0 / 48000,
                                         std::to_string(parked.streams) + " streams left parked, clocks at most " + std::to_string(worst) + " s off"};
    };
    jage::test::timing_holds("audio.streaming returned clocks", "streams closed, clocks within a block", run);
}

// Rule (manual 30): a group's stop gives its streamed voices' streams back.
JAGE_TEST(streaming, a_stopped_group_closes_its_streams) {
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Opus, "group-loop", error);
    JAGE_CHECK(clip != nullptr && a::clip_info(*clip).streamed());
    // the stop's count is the director's and asserted on every run; the closes are the streamer thread's pace
    const auto run = [&] {
        a::Engine& e = offline();
        a::SoundGroupDesc d;
        d.id = "streamed";
        d.params.spatial = a::SpatialMode::TwoD;
        d.params.loop = true;
        d.variations.push_back(a::Variation{clip});
        const a::GroupId g = e.define_group(d);
        (void)e.play(g);
        (void)e.play(g);
        const auto frame = [&](double dt) {
            e.frame(dt);
            p::sleep_ns(static_cast<std::int64_t>(dt * 1e9));
        };
        for (int i = 0; i < 40 && e.stats().streams != 2; ++i) frame(0.05);  // a hang guard: the opens are the streamer's
        const int playing = e.stats().streams;
        const int stopped = e.stop_group(g);
        for (int i = 0; i < 40 && e.stats().streams != 0; ++i) frame(0.05);
        const int left = e.stats().streams;
        std::printf("a streamed group of two loops: %d streams playing, %d stopped, %d streams left\n", playing, stopped, left);
        JAGE_CHECK(playing == 2 && stopped == 2);
        return jage::test::TimingMeasure{left == 0, std::to_string(left) + " streams left after the stop"};
    };
    jage::test::timing_holds("audio.streaming group stop", "every stream closed", run);
}

JAGE_TEST(streaming, a_looping_opus_stream_whose_pre_skip_swallows_its_packets_ends_instead_of_spinning) {
    std::string error;
    const a::ClipRef made = a::make_clip(pcm(48000, 1920, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Opus, "short", error);
    JAGE_CHECK(made != nullptr);
    // two packets decode 1920 frames, fewer than the pre-skip: a pass over them writes nothing, whatever the loop flag says
    auto clip = std::make_shared<a::Clip>(*made);
    clip->preskip = 5700;
    clip->info.frames = 1;
    a::Streamer streamer;
    a::Stream* stream = streamer.open(clip, 0, true);
    const jage::test::HangDeadline wait;
    while (stream != nullptr && stream->priming.load() && wait.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(stream != nullptr && stream->end.load() != UINT64_MAX);
    streamer.close(stream);
    // a blob that declares no frames, or more pre-skip and frames than its packets can decode, makes no clip
    jage::assets::AudioBlob blob;
    jage::assets::AudioTarget target;
    target.format = jage::assets::AudioFormat::Opus;
    JAGE_CHECK(jage::assets::encode_audio(pcm(48000, 1920, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), target, blob, error));
    JAGE_CHECK(a::make_clip(blob, "ok", error) != nullptr);
    jage::assets::AudioBlob none = blob;
    none.frames = 0;
    JAGE_CHECK(a::make_clip(none, "none", error) == nullptr);
    jage::assets::AudioBlob long_skip = blob;
    long_skip.bytes[0] = 0xFF;
    long_skip.bytes[1] = 0xFF;
    JAGE_CHECK(a::make_clip(long_skip, "skip", error) == nullptr);
    // a float blob holds finite samples only: one NaN or infinity would poison every bus and filter it reaches
    jage::assets::AudioTarget flt;
    flt.format = jage::assets::AudioFormat::Float32;
    jage::assets::AudioBlob floats;
    JAGE_CHECK(jage::assets::encode_audio(pcm(48000, 480, [](std::size_t) { return 0.1f; }), flt, floats, error) && a::make_clip(floats, "floats", error) != nullptr);
    const std::uint8_t not_finite[2][4] = {{0, 0, 0xC0, 0x7F}, {0, 0, 0x80, 0x7F}};
    for (const auto& bytes : not_finite) {
        jage::assets::AudioBlob bad = floats;
        std::copy(std::begin(bytes), std::end(bytes), bad.bytes.begin() + 400);
        JAGE_CHECK(a::make_clip(bad, "bad", error) == nullptr && error.find("not finite") != std::string::npos);
    }
}

// Rule (manual 30): each Stream owns a ClipRef, so releasing a streamed clip while it plays never frees it under Stream::decode_some.
JAGE_TEST(streaming, releasing_a_streamed_clip_while_it_plays_keeps_it_alive_until_the_streamer_drops_it) {
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.loop = true;
    // 0.6 s (28,800 frames) exceeds the 0.5 s (24,000-frame) ring, so the streamer keeps decoding clip packets on every refill instead of retaining one loop in the ring
    jage::assets::AudioBlob blob;
    {
        jage::assets::AudioTarget target;
        target.format = jage::assets::AudioFormat::Opus;
        std::string error;
        JAGE_CHECK(jage::assets::encode_audio(pcm(48000, 28800, [](std::size_t i) { return 0.25f * std::sin(static_cast<float>(i) * 2 * 3.14159265f * 330 / 48000); }), target, blob, error));
    }
    const auto make_long = [&] {
        std::string error;
        return a::make_clip(blob, "released-stream", error);
    };
    // 1. Release the caller's ClipRef while playing, drop the pooled voice's ref via reset(), and let poll_slots() close the stream on the main thread while the streamer decodes.
    {
        a::Engine& e = offline();
        float loudest = 0;
        for (int round = 0; round < 12; ++round) {
            a::ClipRef clip = make_long();
            JAGE_CHECK(clip != nullptr && a::clip_info(*clip).streamed());
            const std::weak_ptr<const a::Clip> weak = clip;
            const a::VoiceHandle v = e.play(clip, params);
            clip.reset();
            JAGE_CHECK(v.valid() && !weak.expired());
            wait_for_streams(e);
            for (int f = 0; f < 4; ++f) {
                e.frame(0.04);
                loudest = std::max(loudest, e.buses()[0].meter.rms);
                p::sleep_ns(1'000'000);
            }
            e.reset();
            for (int f = 0; f < 4; ++f) e.frame(0.02);  // mixer finishes fade, poll_slots closes the stream and clears SlotRec
            const jage::test::HangDeadline wait;
            while (!weak.expired() && wait.open()) p::sleep_ns(2'000'000);
            JAGE_CHECK(weak.expired());
        }
        std::printf("    released-while-playing: 12 reset cycles clean, loudest RMS %.3f\n", static_cast<double>(loudest));
        JAGE_CHECK(loudest > 0.1f);
    }
    // 2. Release the caller's ClipRef while playing, drop the pooled voice via reset(), and stop the engine directly while the streamer decodes.
    for (int round = 0; round < 8; ++round) {
        a::Engine& e = offline();
        a::ClipRef clip = make_long();
        JAGE_CHECK(clip != nullptr && a::clip_info(*clip).streamed());
        const std::weak_ptr<const a::Clip> weak = clip;
        const a::VoiceHandle v = e.play(clip, params);
        clip.reset();
        JAGE_CHECK(v.valid() && !weak.expired());
        for (int f = 0; f < 4; ++f) {
            e.frame(0.04);
            p::sleep_ns(1'000'000);
        }
        e.reset();
        e.stop();
        JAGE_CHECK(weak.expired());
    }
}

JAGE_TEST(clip_blob, a_one_frame_opus_loop_reuses_its_decoded_samples) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file("tools/fuzz/seeds/audio_clip_blob/one-frame-loop.bin", bytes));
    JAGE_CHECK(bytes.size() == 1730);
    jage::assets::AudioBlob blob;
    JAGE_CHECK(jage::assets::deserialize_audio_blob(bytes, blob));
    std::string error;
    jage::assets::AudioClip expected;
    JAGE_CHECK(jage::assets::decode_audio_blob(blob, expected, error));
    JAGE_CHECK(expected.samples.size() == 1);
    if (expected.samples.size() != 1) return;
    const std::int64_t cpu_began = p::thread_cpu_ns(), began = p::monotonic_ns();
    const a::ClipRef clip = a::make_clip(blob, "short loop", error);
    JAGE_CHECK(clip != nullptr);
    if (clip == nullptr) return;
    JAGE_CHECK(clip->info.frames == 1 && clip->preskip == 312 && clip->packets.size() == 6);
    {
        a::Streamer streamer;
        a::Stream* stream = streamer.open(clip, 0, true);
        JAGE_CHECK(stream != nullptr);
        if (stream != nullptr) {
            const jage::test::HangDeadline wait;
            while (stream->priming.load() && wait.open()) p::sleep_ns(1'000'000);
            if (stream->priming.load()) { JAGE_CHECK(false); return; }
            JAGE_CHECK(stream->written.load() >= 6000 && stream->end.load() == UINT64_MAX);
            for (std::size_t i = 0; i < 6000; ++i) JAGE_CHECK(std::fabs(stream->ring[i] - expected.samples[0]) < 1e-7f);
            streamer.close(stream);
        }
    }
    // both clocks before hang_guard, whose first load read may block
    const double cpu_ms = static_cast<double>(p::thread_cpu_ns() - cpu_began) / 1e6;
    const double wall_ms = static_cast<double>(p::monotonic_ns() - began) / 1e6;
    std::printf("    one-frame Opus loop: wall %.3f ms, cpu %.3f ms\n", wall_ms, cpu_ms);
#if !defined(__EMSCRIPTEN__)  // wasm32 has no CPU clock: its thread_cpu_ns is wall time, which a loaded host stretches
    jage::test::hang_guard("one-frame Opus loop calling thread", cpu_ms, 50, "ms CPU");
#endif
    jage::test::hang_guard("one-frame Opus loop open and close", wall_ms, 250, "ms");
    blob.frames = 257;
    JAGE_CHECK(jage::assets::decode_audio_blob(blob, expected, error) && expected.samples.size() == blob.frames);
    const a::ClipRef longer = a::make_clip(blob, "seeked loop", error);
    JAGE_CHECK(longer != nullptr);
    if (longer == nullptr || expected.samples.size() != blob.frames) return;
    a::Streamer streamer;
    a::Stream* stream = streamer.open(longer, 128, true);
    JAGE_CHECK(stream != nullptr);
    if (stream == nullptr) return;
    std::uint64_t consumed = 0;
    const std::int64_t deadline = p::monotonic_ns() + 30'000'000'000;  // a hang deadline: the loop ends once 50000 samples arrived
    bool samples_match = true;
    while (consumed < 50000 && p::monotonic_ns() < deadline) {
        const std::uint64_t written = stream->written.load(std::memory_order_acquire);
        for (; consumed < written; ++consumed) {
            const float sample = stream->ring[static_cast<std::size_t>(consumed % stream->capacity)];
            samples_match = samples_match && std::fabs(sample - expected.samples[static_cast<std::size_t>((128 + consumed) % blob.frames)]) < 1e-7f;
        }
        stream->read.store(consumed, std::memory_order_release);
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(consumed >= 50000 && samples_match && stream->end.load() == UINT64_MAX);
    streamer.close(stream);
}

// Acceptance: an ADPCM blob carries the decoder's states, a clip reads from any frame what the whole decode gives, and a short table is refused.
JAGE_TEST(clip_blob, an_adpcm_blob_brings_its_seek_states_and_one_without_them_is_refused_naming_the_clip) {
    jage::assets::AudioClip source;
    source.sample_rate = 48000;
    source.channels = 2;
    for (std::size_t i = 0; i < 5000; ++i) source.samples.insert(source.samples.end(), {0.4f * std::sin(static_cast<float>(i) * 0.031f), 0.3f * std::cos(static_cast<float>(i) * 0.017f)});
    jage::assets::AudioTarget target;
    target.format = jage::assets::AudioFormat::AdpcmIma;
    jage::assets::AudioBlob blob;
    std::string error;
    JAGE_CHECK(jage::assets::encode_audio(source, target, blob, error) && blob.seek.size() == 5 * 2);
    jage::assets::AudioBlob read;
    JAGE_CHECK(jage::assets::deserialize_audio_blob(jage::assets::serialize_audio_blob(blob), read) && read.seek.size() == blob.seek.size() && read.bytes == blob.bytes);
    for (std::size_t i = 0; i < read.seek.size() && i < blob.seek.size(); ++i) JAGE_CHECK(read.seek[i].predictor == blob.seek[i].predictor && read.seek[i].index == blob.seek[i].index);
    jage::assets::AudioClip whole;
    JAGE_CHECK(jage::assets::decode_audio_blob(blob, whole, error) && whole.samples.size() == 10000);
    const a::ClipRef clip = a::make_clip(read, "seek states", error);
    JAGE_CHECK(clip != nullptr && clip->seek.size() == 5);
    if (clip == nullptr || whole.samples.size() != 10000) return;
    for (const std::uint64_t from : {std::uint64_t{0}, std::uint64_t{1023}, std::uint64_t{1024}, std::uint64_t{3000}, std::uint64_t{4900}}) {
        std::uint64_t frame = from;
        a::ImaState ima[2]{};
        bool valid = false;
        std::vector<float> out(200);
        (void)a::read_memory(*clip, frame, ima, valid, out.data(), 100, false);
        bool same = true;
        for (std::size_t i = 0; i < 200 && from * 2 + i < whole.samples.size(); ++i) same = same && std::fabs(out[i] - whole.samples[static_cast<std::size_t>(from * 2 + i)]) < 1e-6f;
        JAGE_CHECK(same);
    }
    jage::assets::AudioBlob shorter = blob;
    shorter.seek.resize(4 * 2);
    JAGE_CHECK(a::make_clip(shorter, "short table", error) == nullptr && error == "audio clip short table: 4 ADPCM seek states for 5000 frames, 5 expected (derive it again)");
    shorter.seek.clear();
    JAGE_CHECK(a::make_clip(shorter, "no table", error) == nullptr && error.starts_with("audio clip no table: 0 ADPCM seek states"));
}

JAGE_TEST(scheduling, a_delayed_start_lands_on_its_mixer_frame) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef click = a::make_clip(pcm(48000, 64, [](std::size_t) { return 0.5f; }), a::ClipFormat::Float32, "click", error);
    e.frame(0.05);
    const jage::test::TempDir wav_tmp_5("audio-schedule");
    const std::string wav = wav_tmp_5.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    a::PlayOptions o;
    o.delay = 0.25;
    (void)e.play(click, params, o);
    e.frame(0.5);
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    std::size_t first = out.frames();
    for (std::size_t i = 0; i < out.frames(); ++i) if (std::fabs(out.samples[i * 2]) > 0.01f) { first = i; break; }
    JAGE_CHECK(first == 12000);  // 0.25 s at 48 kHz after the play: the capture starts on the play's mixer frame
    (void)p::remove_file(wav);
}

JAGE_TEST(scheduling, sounds_started_while_paused_start_at_the_unpause_once_each) {
    // a player's hidden frames start sounds while the game's audio waits for the fade
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef short_clip = a::make_clip(pcm(48000, 4800, [](std::size_t) { return 0.1f; }), a::ClipFormat::Float32, "short", error);
    const a::ClipRef long_clip = a::make_clip(pcm(48000, 9600, [](std::size_t) { return 0.2f; }), a::ClipFormat::Float32, "long", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.reverb_send = 0;
    const jage::test::TempDir wav_tmp_6("audio-paused-starts");
    const std::string wav = wav_tmp_6.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    e.set_paused(true);
    (void)e.play(short_clip, params, {});
    e.frame(0.05);
    (void)e.play(long_clip, params, {});
    e.frame(0.05);
    e.set_paused(false);
    for (int f = 0; f < 6; ++f) e.frame(0.05);
    e.stop_capture();
    e.set_paused(false);
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    std::size_t first = out.frames();
    for (std::size_t i = 0; i < out.frames(); ++i) if (std::fabs(out.samples[i * 2]) > 0.001f) { first = i; break; }
    JAGE_CHECK(first > 0 && first + 9800 < out.frames());
    if (first == 0 || first + 9800 >= out.frames()) return;
    // both from their first sample at the unpause, each once: the sum, then the long one alone, then silence
    const float both = out.samples[(first + 100) * 2], alone = out.samples[(first + 4900) * 2], after = out.samples[(first + 9700) * 2];
    std::printf("after the unpause: %.4f with both, %.4f with the long one, %.4f after both\n", static_cast<double>(both), static_cast<double>(alone), static_cast<double>(after));
    JAGE_CHECK(alone > 0.01f && std::fabs(both - 1.5f * alone) < 0.01f * alone && std::fabs(after) < 0.001f);
    (void)p::remove_file(wav);
}

JAGE_TEST(command_ring, a_full_ring_loses_no_start_and_no_stop) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef low = a::make_clip(pcm(48000, 4800, [](std::size_t) { return 0.1f; }), a::ClipFormat::Float32, "low", error);
    const a::ClipRef high = a::make_clip(pcm(48000, 4800, [](std::size_t) { return 0.2f; }), a::ClipFormat::Float32, "high", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.loop = true;
    params.reverb_send = 0;
    const jage::test::TempDir wav_tmp_7("audio-ring");
    const std::string wav = wav_tmp_7.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    const a::VoiceHandle held = e.play(low, params, {});
    e.frame(0.02);
    // the offline mixer drains the ring only when a frame pulls it, so these fill it
    const std::uint64_t dropped = e.stats().dropped_commands;
    for (int i = 0; i < 9000; ++i) e.set_volume_scale(held, 1);
    JAGE_CHECK(e.stats().dropped_commands > dropped);
    const a::VoiceHandle late = e.play(high, params, {});
    JAGE_CHECK(e.active(late) && !e.voice(late).real);  // its start did not fit: no mixer voice is held for it
    e.stop(held);                                       // nor does this stop
    for (int f = 0; f < 3; ++f) e.frame(0.02);
    e.stop_capture();
    JAGE_CHECK(e.voice(late).real && e.voice(late).time > 0);
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    JAGE_CHECK(out.frames() > 2000);
    const float first = out.samples[500 * 2], last = out.samples[(out.frames() - 1) * 2];
    JAGE_CHECK(first > 0.01f && std::fabs(last - 2 * first) < 0.01f * first);  // only the late voice sounds: the held one stopped
    (void)p::remove_file(wav);
}

JAGE_TEST(underrun, a_stream_that_runs_dry_holds_its_position) {
    a::Mixer m(48000, 2);
    a::Clip clip;
    clip.info.rate = 48000;
    clip.info.channels = 1;
    clip.info.frames = 100000;
    a::Stream s;
    s.clip = a::ClipRef(&clip, [](const a::Clip*) {});
    s.channels = 1;
    s.capacity = 2048;
    s.ring.assign(2048, 0.0f);
    auto value = [](std::uint64_t i) { return static_cast<float>(i + 1) * 1e-5f; };
    auto deliver = [&](std::uint64_t frames) {
        const std::uint64_t w = s.written.load();
        for (std::uint64_t i = w; i < w + frames; ++i) s.ring[i % s.capacity] = value(i);
        s.written.store(w + frames);
    };
    a::Command start;
    start.type = a::CommandType::Start;
    start.generation = 1;
    start.start = {&clip, &s, 0, 0, false, true, false, 0, 1, false, 0, a::VoiceCurve::none(), a::VoiceCurve::none()};
    a::Command params;
    params.type = a::CommandType::Params;
    params.generation = 1;
    params.params.gains[0][0] = params.params.gains[0][1] = 1;
    params.params.step = 1;
    params.params.shadow_hz[0] = params.params.shadow_hz[1] = 20000;
    JAGE_CHECK(m.commands.push(start) && m.commands.push(params));
    deliver(300);
    std::vector<float> out(256 * 2);
    m.render(out.data(), 256, 0);
    JAGE_CHECK(std::fabs(out[255 * 2] - value(255)) < 1e-6f);
    // the stream runs dry inside the next block: the voice plays what it has, then silence, and holds its position
    m.render(out.data(), 256, 0);
    JAGE_CHECK(std::fabs(out[41 * 2] - value(297)) < 1e-6f && out[100 * 2] == 0.0f);
    JAGE_CHECK(m.fb[0].position.load() == 298 && m.stream_underruns.load() == 1);
    // the frames arrive: playback continues with the first frame it missed
    deliver(700);
    m.render(out.data(), 256, 0);
    JAGE_CHECK(std::fabs(out[0] - value(298)) < 1e-6f && std::fabs(out[255 * 2] - value(553)) < 1e-6f);
    JAGE_CHECK(m.fb[0].position.load() == 554);
}

namespace {
// a mixer voice on a hand-fed stream whose frame i holds value(i)
struct FedStream {
    a::Mixer m{48000, 2};
    a::Clip clip;
    a::Stream s;
    a::Command start, params;
    static float value(std::uint64_t i) { return static_cast<float>(i % 40000 + 1) * 1e-5f; }
    explicit FedStream(std::uint32_t capacity) {
        clip.info.rate = 48000;
        clip.info.channels = 1;
        clip.info.frames = 1000000;
        s.clip = a::ClipRef(&clip, [](const a::Clip*) {});
        s.channels = 1;
        s.capacity = capacity;
        s.ring.assign(capacity, 0.0f);
        start.type = a::CommandType::Start;
        start.generation = 1;
        start.start = {&clip, &s, 0, 0, false, true, false, 0, 1, false, 0, a::VoiceCurve::none(), a::VoiceCurve::none()};
        params.type = a::CommandType::Params;
        params.generation = 1;
        params.params.gains[0][0] = params.params.gains[0][1] = 1;
        params.params.shadow_hz[0] = params.params.shadow_hz[1] = 20000;
    }
    void deliver(std::uint64_t frames) {
        const std::uint64_t w = s.written.load();
        for (std::uint64_t i = w; i < w + frames; ++i) s.ring[i % s.capacity] = value(i);
        s.written.store(w + frames);
    }
    bool pitch(double step) {
        params.params.step = step;
        return m.commands.push(params);
    }
};
}  // namespace

JAGE_TEST(underrun, a_nan_pitch_plays_at_the_clips_rate) {
    // a NaN step (a NaN position's Doppler) was cast to an integer step on the audio thread: 0 on arm64, the voice stood still
    FedStream f(4096);
    JAGE_CHECK(f.m.commands.push(f.start) && f.pitch(std::numeric_limits<double>::quiet_NaN()));
    f.deliver(1000);
    std::vector<float> out(256 * 2);
    f.m.render(out.data(), 256, 0);
    const std::uint64_t at = f.m.fb[0].position.load();
    std::printf("NaN pitch: the voice at stream frame %llu after 256 output frames\n", static_cast<unsigned long long>(at));
    JAGE_CHECK(at == 256 && std::fabs(out[255 * 2] - FedStream::value(255)) < 1e-6f);
    // NaN gains, send and binaural delays (a NaN position's panning) are silence: no NaN reaches the master or a delay's integer cast
    FedStream g(4096);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    g.params.params.gains[0][0] = g.params.params.gains[0][1] = nan;
    g.params.params.send[0] = g.params.params.send[1] = g.params.params.send[2] = nan;
    g.params.params.binaural = true;
    g.params.params.delay[0] = g.params.params.delay[1] = nan;
    JAGE_CHECK(g.m.commands.push(g.start) && g.pitch(1));
    g.deliver(1000);
    g.m.render(out.data(), 256, 0);
    std::size_t bad = 0;
    for (const float x : out) if (x != 0.0f) ++bad;
    std::printf("NaN gains and delays: %zu of %zu output samples not silent\n", bad, out.size());
    JAGE_CHECK(bad == 0);
}

JAGE_TEST(underrun, a_starved_fast_voice_stays_on_its_stream) {
    // pitch 64 runs past what the streamer delivered: the skip drops the frames as they arrive, so the voice plays the frames it reports
    FedStream f(65536);
    JAGE_CHECK(f.m.commands.push(f.start) && f.pitch(64));
    f.deliver(300);
    std::vector<float> out(256 * 2);
    f.m.render(out.data(), 64, 0);
    JAGE_CHECK(f.pitch(1));
    f.deliver(60000);
    f.m.render(out.data(), 256, 0);
    const std::uint64_t at = f.m.fb[0].position.load();
    f.m.render(out.data(), 256, 0);
    double worst = 0;
    for (std::uint64_t k = 0; k < 256; ++k) worst = std::max(worst, std::fabs(static_cast<double>(out[static_cast<std::size_t>(k * 2)] - FedStream::value(at + k))) / 1e-5);
    std::printf("starved pitch 64: voice at stream frame %llu, stream read %llu, played frames at most %.2f frames from it\n", static_cast<unsigned long long>(at),
                static_cast<unsigned long long>(f.s.read.load()), worst);
    JAGE_CHECK(at > 300 && worst < 1.01);
}

JAGE_TEST(underrun, stopping_a_starved_stream_ends_the_voice_without_waiting_for_refill) {
    // a stopping voice whose stream ring is dry has no samples to fade: it ends at once instead of holding its slot and clip until refill
    FedStream f(2048);
    JAGE_CHECK(f.m.commands.push(f.start) && f.pitch(1));
    f.deliver(300);
    std::vector<float> out(256 * 2);
    f.m.render(out.data(), 256, 0);
    f.m.render(out.data(), 256, 0);
    JAGE_CHECK(f.m.stream_underruns.load() == 1 && f.m.fb[0].ended.load() == 0);
    a::Command stop;
    stop.type = a::CommandType::Stop;
    stop.generation = 1;
    JAGE_CHECK(f.m.commands.push(stop));
    f.m.render(out.data(), 256, 0);
    JAGE_CHECK(f.m.fb[0].ended.load() == 1 && f.m.stream_underruns.load() == 1);
    // a stream that runs dry mid-fade ends on the dry frame too
    FedStream mid(2048);
    JAGE_CHECK(mid.m.commands.push(mid.start) && mid.pitch(1));
    mid.deliver(340);
    mid.m.render(out.data(), 256, 0);
    JAGE_CHECK(mid.m.commands.push(stop));
    mid.m.render(out.data(), 256, 0);
    JAGE_CHECK(mid.m.fb[0].ended.load() == 1 && mid.m.stream_underruns.load() == 0);
}

JAGE_TEST(underrun, a_full_capture_ring_counts_what_it_left_out) {
    // a reader 8 s behind lost blocks without a trace: a recording's sound then ran early against its video for good
    a::Mixer m(48000, 2);
    m.capture_on.store(true);
    std::vector<float> out(512 * 2);
    for (int i = 0; i < 1000; ++i) m.render(out.data(), 512, 0);
    const std::uint64_t kept = m.capture_written.load(), lost = m.capture_dropped.load();
    std::printf("capture ring over 10.7 s unread: %llu samples kept, %llu counted as lost\n", static_cast<unsigned long long>(kept), static_cast<unsigned long long>(lost));
    JAGE_CHECK(kept + lost == 1000u * 512u * 2u && lost > 0);
}

JAGE_TEST(underrun, a_voice_reads_on_past_two_to_the_32_stream_frames) {
    // 2^32 frames are 24.86 hours at 48 kHz: the read position crosses them inside the first block and stays in its window
    a::Mixer m(48000, 2);
    a::Clip clip;
    clip.info.rate = 48000;
    clip.info.channels = 1;
    clip.info.frames = 100000;
    a::Stream s;
    s.clip = a::ClipRef(&clip, [](const a::Clip*) {});
    s.channels = 1;
    s.capacity = 8192;
    s.ring.assign(8192, 0.0f);
    auto value = [](std::uint64_t i) { return static_cast<float>(i % 4096 + 1) * 1e-4f; };
    auto deliver = [&](std::uint64_t frames) {
        const std::uint64_t w = s.written.load();
        for (std::uint64_t i = w; i < w + frames; ++i) s.ring[i % s.capacity] = value(i);
        s.written.store(w + frames);
    };
    a::Command start;
    start.type = a::CommandType::Start;
    start.generation = 1;
    start.start = {&clip, &s, 0, 0, true, true, false, 0, 1, false, 0, a::VoiceCurve::none(), a::VoiceCurve::none()};
    a::Command params;
    params.type = a::CommandType::Params;
    params.generation = 1;
    params.params.gains[0][0] = params.params.gains[0][1] = 1;
    params.params.step = 1;
    params.params.shadow_hz[0] = params.params.shadow_hz[1] = 20000;
    JAGE_CHECK(m.commands.push(start) && m.commands.push(params));
    deliver(16);
    std::vector<float> out(256 * 2);
    m.render(out.data(), 1, 0);
    const std::uint64_t first = (std::uint64_t{1} << 32) - 100;
    const std::uint64_t read = s.read.load();
    m.place_for_test(0, first);
    deliver(8000);
    std::uint64_t wrong = 0;
    for (int block = 0; block < 12; ++block) {
        std::fill(out.begin(), out.end(), 0.0f);
        m.render(out.data(), 256, 0);
        for (std::uint64_t k = 0; k < 256; ++k)
            if (std::fabs(out[static_cast<std::size_t>(k * 2)] - value(read + 1 + static_cast<std::uint64_t>(block) * 256 + k)) > 1e-6f) ++wrong;
        if (wrong != 0) break;
    }
    JAGE_CHECK(wrong == 0);
    JAGE_CHECK(m.fb[0].position.load() == (first + 12 * 256) % clip.info.frames);
    // at pitch 1.5 the fraction carries into the frame across the same boundary: 3072 output frames read 4608 source frames
    a::Mixer fast(48000, 2);
    a::Stream s2;
    s2.clip = a::ClipRef(&clip, [](const a::Clip*) {});
    s2.channels = 1;
    s2.capacity = 8192;
    s2.ring.assign(8192, 0.0f);
    s2.written.store(8192);
    start.start.stream = &s2;
    params.params.step = 1.5;
    JAGE_CHECK(fast.commands.push(start) && fast.commands.push(params));
    fast.render(out.data(), 1, 0);
    fast.place_for_test(0, first);
    for (int block = 0; block < 12; ++block) fast.render(out.data(), 256, 0);
    JAGE_CHECK(fast.fb[0].position.load() == (first + 4608) % clip.info.frames);
}

JAGE_TEST(components, a_suspension_pauses_the_engine_and_the_resume_keeps_a_hold_the_splash_still_has) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef tone = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.2f; }), a::ClipFormat::Float32, "tone", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.loop = true;
    params.reverb_send = 0;
    const jage::test::TempDir wav_tmp_8("audio-suspend-hold");
    const std::string wav = wav_tmp_8.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    (void)e.play(tone, params, {});
    e.frame(0.05);
    // the splash holds, a suspension comes and goes: the splash's hold stays, and the game's own pause is neither set nor cleared
    e.hold(a::HoldReason::Splash, true);
    e.hold(a::HoldReason::Suspended, true);
    JAGE_CHECK(e.silenced() && !e.paused() && e.held(a::HoldReason::Suspended));
    e.frame(0.05);
    e.hold(a::HoldReason::Suspended, false);
    JAGE_CHECK(e.silenced() && e.held(a::HoldReason::Splash) && !e.held(a::HoldReason::Suspended));
    e.frame(0.05);
    e.hold(a::HoldReason::Splash, false);
    JAGE_CHECK(!e.silenced());
    e.frame(0.05);
    e.set_paused(true);
    e.hold(a::HoldReason::Suspended, true);
    e.hold(a::HoldReason::Suspended, false);
    JAGE_CHECK(e.paused() && e.silenced());
    e.set_paused(false);
    e.frame(0.05);
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    // 50 ms frames: playing, held, held by the splash alone, playing again
    const auto level = [&](std::size_t frame) { return frame < out.frames() ? std::fabs(out.samples[frame * 2]) : 0.0f; };
    JAGE_CHECK(level(1200) > 0.01f && level(3600) < 0.001f && level(6000) < 0.001f && level(8400) > 0.01f);
    (void)p::remove_file(wav);
}

// A host's focus hold stands the game's voices where they are and resumes them from there; the cut and the release ramp, so no sample steps.
JAGE_TEST(components, a_focus_hold_freezes_the_voices_and_ramps_the_cut_and_the_release) {
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef tone = a::make_clip(pcm(48000, 480000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Float32, "focus-tone", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.reverb_send = 0;
    const jage::test::TempDir wav_tmp("audio-focus-hold");
    const std::string wav = wav_tmp.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    const a::VoiceHandle voice = e.play(tone, params, {});
    e.frame(0.05);
    e.frame(0.05);
    const double playing = e.voice(voice).time;
    e.hold(a::HoldReason::Focus, true);
    JAGE_CHECK(e.silenced() && !e.paused() && e.held(a::HoldReason::Focus));
    e.frame(0.05);
    const double at_hold = e.voice(voice).time;
    e.frame(0.05);
    e.frame(0.05);
    const double still = e.voice(voice).time;
    e.hold(a::HoldReason::Focus, false);
    JAGE_CHECK(!e.silenced());
    e.frame(0.05);
    e.frame(0.05);
    const double after = e.voice(voice).time;
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    float steepest = 0, loudest_held = 0;
    for (std::size_t i = 1; i < out.frames(); ++i) steepest = std::max(steepest, std::fabs(out.samples[i * 2] - out.samples[(i - 1) * 2]));
    for (std::size_t i = 5056; i < 12000 && i < out.frames(); ++i) loudest_held = std::max(loudest_held, std::fabs(out.samples[i * 2]));
    std::printf("focus hold: voice at %.4f s playing, %.4f s at the hold, %.4f s after 0.1 s held, %.4f s after the release; steepest step %.4f, loudest held sample %.5f\n",
                playing, at_hold, still, after, static_cast<double>(steepest), static_cast<double>(loudest_held));
    JAGE_CHECK(playing > 0.05 && still == at_hold && after > still + 0.05);
    JAGE_CHECK(out.frames() > 12000 && steepest < 0.02f && loudest_held < 0.0001f);
    (void)p::remove_file(wav);
}

JAGE_TEST(components, a_listener_volume_holds_for_the_sound_of_the_same_frame_and_ramps_under_a_running_one) {
    a::engine().stop();  // the case before may still fade out
    a::Engine& e = offline();
    std::string error;
    const a::ClipRef tone = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.2f; }), a::ClipFormat::Float32, "tone", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.loop = true;
    const jage::test::TempDir wav_tmp("audio-listener-volume-first");
    const std::string wav = wav_tmp.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    e.set_listener_volume(0.0f);
    (void)e.play(tone, params, {});
    e.frame(0.05);
    e.frame(0.05);
    e.set_listener_volume(1.0f);
    e.frame(0.05);
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out) && out.frames() == 7200);
    float first = 0, steepest = 0, last = 0;
    for (std::size_t i = 1; i < out.frames(); ++i) {
        const float now = std::fabs(out.samples[i * 2]), before = std::fabs(out.samples[(i - 1) * 2]);
        if (i < 4800) first = std::max({first, now, before});
        else steepest = std::max(steepest, std::fabs(now - before));
        last = now;
    }
    std::printf("    at volume 0 the loudest sample is %.6f; back at 1 the tone reaches %.4f in steps of at most %.5f\n", static_cast<double>(first), static_cast<double>(last), static_cast<double>(steepest));
    JAGE_CHECK(first == 0 && last > 0.05f && steepest < last / 128);
    e.reset();
}

// The global listener volume setting multiplies the active AudioListener component volume across frames.
JAGE_TEST(components, listener_volume_setting_multiplies_the_scene_listener) {
    a::Engine& e = offline();
    std::string error;
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    a::attach_world(world);
    const a::ClipRef tone = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.2f; }), a::ClipFormat::Float32, "tone", error);
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.loop = true;
    params.reverb_send = 0;
    const jage::test::TempDir wav_tmp("audio-listener-volume");
    const std::string wav = wav_tmp.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    (void)e.play(tone, params, {});
    e.set_listener_volume(1.0f);
    a::host_frame(0.05);
    e.set_listener_volume(0.0f);
    a::host_frame(0.05);
    a::host_frame(0.05);
    JAGE_CHECK(e.listener_volume() == 0.0f);
    e.set_listener_volume(0.5f);
    world.get<a::AudioListener>(ears)->volume = 0.5f;
    a::host_frame(0.05);
    a::host_frame(0.05);
    JAGE_CHECK(e.listener_volume() == 0.5f && e.listener().volume == 0.5f);
    e.stop_capture();
    a::detach_world(world);
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    const auto level = [&](std::size_t frame) { return frame < out.frames() ? std::fabs(out.samples[frame * 2]) : 0.0f; };
    const float full = level(1200), silent = level(6000), quarter = level(10800);
    JAGE_CHECK(full > 0.05f && silent < 0.001f && std::fabs(quarter - full * 0.25f) < 0.01f);
    e.reset();
    JAGE_CHECK(e.listener_volume() == 1.0f);
    (void)p::remove_file(wav);
}

JAGE_TEST(components, a_listener_pose_preserves_volume_and_returns_to_the_moving_entity) {
    (void)offline();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    const auto ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<a::AudioListener>(ears)->volume = 0.3f;
    auto& matrix = world.get<jage::scene::LocalToWorld>(ears)->value;
    matrix = jage::scene::Mat4::translation(3, 0, 0);
    a::attach_world(world);
    a::host_frame(0.05);
    a::ListenerPose pose{&world, {9, 0, 0}, {0, 1, 0, 0}};
    a::host_frame(0.05, &pose);
    auto listener = a::engine().listener();
    JAGE_CHECK(listener.position.x == 9 && listener.rotation.y == 1 && listener.volume == 0.3f);
    JAGE_CHECK(listener.velocity.x == 0);
    pose.position.x += 1;
    a::host_frame(0.05, &pose);
    JAGE_CHECK(std::fabs(a::engine().listener().velocity.x - 20.0f) < 1e-3f);
    matrix = jage::scene::Mat4::translation(4, 0, 0);
    a::host_frame(0.05);
    listener = a::engine().listener();
    JAGE_CHECK(listener.position.x == 4 && listener.rotation.w == 1 && listener.volume == 0.3f);
    JAGE_CHECK(listener.velocity.x == 0);
    a::detach_world(world);
}

JAGE_TEST(components, a_listener_starts_still_where_it_spawns) {
    // its first tick differentiated against the origin: 1 km away at 20 Hz read 20 km/s and clamped every Doppler pitch
    (void)offline();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::translation(1000, 0, 0);
    a::attach_world(world);
    a::host_frame(0.05);
    const a::Vec3 v0 = a::engine().listener().velocity;
    JAGE_CHECK(v0.x == 0 && v0.y == 0 && v0.z == 0);
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::translation(1001, 0, 0);
    a::host_frame(0.05);
    JAGE_CHECK(std::fabs(a::engine().listener().velocity.x - 20.0f) < 1e-3f);
    a::detach_world(world);
}

// Acceptance: a floating origin's move under a listener walking 1 m per tick reads as its walk, not as the 1 km the move took it.
JAGE_TEST(components, a_floating_origin_move_is_no_listener_motion) {
    (void)offline();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    const jage::ecs::Entity origin = world.create<jage::scene::SceneOrigin>();
    world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch watch(world);
    (void)watch.moved();
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::translation(999, 0, 0);
    a::attach_world(world);
    a::host_frame(0.05);
    // one tick later: 1 m further east, and the origin moved 1 km east under it, so its float position is near the new origin
    world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(watch.moved());
    const jage::schema::Vec3 at = watch.map(jage::schema::Vec3{1000, 0, 0});
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::translation(at.x, at.y, at.z);
    a::host_frame(0.05);
    const a::Vec3 v = a::engine().listener().velocity;
    std::printf("listener across a 1 km origin move: velocity %.4f %.4f %.4f m/s\n", static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z));
    JAGE_CHECK(std::fabs(v.x - 20.0f) < 0.05f && std::fabs(v.y) < 0.05f && std::fabs(v.z) < 0.05f);
    a::detach_world(world);
}

JAGE_TEST(components, a_clip_names_its_whole_64_bit_asset_id) {
    // asset ids are random 64-bit numbers: through audio_clip_info's double the low 11 bits of this one were lost
    (void)offline();
    const std::uint64_t id = 0xfedcba9876543211ull;
    const jage::test::TempDir project_tmp_9("audio-asset-id", false);
    const std::string& project = project_tmp_9.path();
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    JAGE_CHECK(p::write_file(p::join(project, "assets/tone.wav"), jage::assets::encode_wav(pcm(48000, 4800, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.06f); }))));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "fedcba9876543211", "path": "tone.wav", "licence": "proprietary", "settings": {}}]})"));
    a::set_project(project);
    const JageApi& api = jage::scripting::api();
    const std::uint64_t clip = api.audio_clip_load(id);
    JAGE_CHECK(clip != 0 && api.audio_clip_asset(clip) == id);
    JAGE_CHECK(static_cast<std::uint64_t>(api.audio_clip_info(clip, JAGE_AUDIO_CLIP_ASSET)) != id);  // the double's 53 bits
    api.audio_clip_release(clip);
    JAGE_CHECK(api.audio_clip_asset(0) == 0);
    a::set_project("");
    (void)p::remove_directory(project);
}

JAGE_TEST(components, an_audio_source_plays_by_its_flag_and_follows_its_entity_without_writing_the_world) {
    a::Engine& e = offline();
    // a project with one WAV asset and its own cold derivation cache
    const jage::test::TempDir project_tmp_10("audio-project", false);
    const std::string& project = project_tmp_10.path();
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), "{}\n"));
    JAGE_CHECK(p::write_file(p::join(project, "assets/tone.wav"), jage::assets::encode_wav(pcm(48000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.06f); }))));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}}]})"));
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    const jage::ecs::Entity src = world.create<jage::scene::Transform, a::AudioSource>();
    a::AudioSource& s = *world.get<a::AudioSource>(src);
    s.clip.id = 0xa1;
    s.loop = true;
    s.spatial_blend = 1;
    s.play_on_awake = false;  // the flag's test: no wake
    world.get<jage::scene::LocalToWorld>(src)->value = jage::scene::Mat4::translation(4, 0, 0);  // four metres to the right
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
    a::attach_world(world, project);
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 0);  // not playing yet
    world.get<a::AudioSource>(src)->playing = true;
    const std::uint64_t before = jage::ecs::world_hash(world);
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 1);
    // wait on the clip worker's condition variable, settle the voice into a slot, then pull one offline block to mix it
    a::ClipRef clip = a::source_clip(world, 0xa1);
    std::string error;
    JAGE_CHECK(a::wait_clip(clip, error));
    if (e.stats().real == 0) a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 1 && e.stats().real == 1);
    const std::uint64_t before_mix = e.mixer_frames();
    a::host_frame(0.05);
    JAGE_CHECK(e.mixer_frames() > before_mix && e.voice(a::source_voice(world, src.id())).time > 0);
    JAGE_CHECK(jage::ecs::world_hash(world) == before);  // playback is a projection: the world is as the game left it
    const std::vector<a::BusState> b = e.buses();
    JAGE_CHECK(b[0].meter.rms > 0.01f);
    world.get<a::AudioSource>(src)->playing = false;
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 0);  // a falling flag stops it
    world.get<a::AudioSource>(src)->playing = true;
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 1);
    world.destroy(src);
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 0);  // the entity took its voice along
    a::detach_world(world);
    (void)p::remove_directory(project);
}

namespace {
// A project with one WAV asset, 0xa1: a 1 s tone
jage::test::TempDir tone_project(const char* tag) {
    jage::test::TempDir project_dir(tag, false);
    const std::string& project = project_dir.path();
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    JAGE_CHECK(p::write_file(p::join(project, "assets/tone.wav"), jage::assets::encode_wav(pcm(48000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.06f); }))));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}}]})"));
    return project_dir;
}

// The audio warnings while it lives, passed on to the sink before it.
struct AudioWarnings {
    int count = 0;
    std::string last;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    AudioWarnings() noexcept { before = jage::core::diagnostic_sink(&before_user); jage::core::set_diagnostic_sink(&sink, this); }
    ~AudioWarnings() { jage::core::set_diagnostic_sink(before, before_user); }
    AudioWarnings(const AudioWarnings&) = delete;
    AudioWarnings& operator=(const AudioWarnings&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto& w = *static_cast<AudioWarnings*>(user);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "audio") { ++w.count; w.last = std::string(d.message); }
        if (w.before != nullptr) w.before(d, w.before_user);
    }
};
}  // namespace

// Bug: an authored AudioSource with play_on_awake and a clip stayed silent unless the game set playing.
JAGE_TEST(components, an_authored_source_starts_by_play_on_awake_alone) {
    a::Engine& e = offline();
    const jage::test::TempDir project_dir = tone_project("audio-awake");
    const std::string& project = project_dir.path();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
    const auto source = [&](bool awake) {
        const jage::ecs::Entity src = world.create<jage::scene::Transform, a::AudioSource>();
        a::AudioSource& s = *world.get<a::AudioSource>(src);
        s.clip.id = 0xa1;
        s.loop = true;
        s.spatial_blend = 0;
        s.play_on_awake = awake;
        return src;
    };
    const jage::ecs::Entity music = source(true);
    const jage::ecs::Entity quiet = source(false);
    a::attach_world(world, project);
    const std::uint64_t before = jage::ecs::world_hash(world);
    a::host_frame(0.05);
    const JageApi& api = jage::scripting::api();
    std::printf("after the first read: voices %d, the woken source playing %g, the other %g\n", e.stats().voices,
                api.audio_source_state(jage::scripting::handle(world), music.id(), 1), api.audio_source_state(jage::scripting::handle(world), quiet.id(), 1));
    JAGE_CHECK(e.stats().voices == 1 && api.audio_source_state(jage::scripting::handle(world), music.id(), 1) == 1 && e.active(a::source_voice(world, music.id())));
    JAGE_CHECK(!world.get_read<a::AudioSource>(music)->playing && jage::ecs::world_hash(world) == before);  // the start is the system's: the world is untouched
    // clearing the flag afterwards changes nothing; a stop ends the wake
    world.get<a::AudioSource>(music)->play_on_awake = false;
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 1);
    JAGE_CHECK(api.audio_source_pause(jage::scripting::handle(world), music.id(), 2) == 0);
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 0);
    // disabled and enabled again it wakes again
    world.get<a::AudioSource>(music)->play_on_awake = true;
    world.set_enabled(music, false);
    a::host_frame(0.05);
    world.set_enabled(music, true);
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 1);
    // a fall of playing ends the wake: what a C++ module or property.set writes
    world.get<a::AudioSource>(music)->playing = true;
    a::host_frame(0.05);
    world.get<a::AudioSource>(music)->playing = false;
    a::host_frame(0.05);
    std::printf("after playing rose and fell: voices %d\n", e.stats().voices);
    JAGE_CHECK(e.stats().voices == 0);
    a::detach_world(world);
    (void)p::remove_directory(project);
}

// A river's source plays from the foot of its fall, at the point nearest the listener and as loud as the water comes down; without the
// switch from its own place.
JAGE_TEST(components, a_rivers_source_plays_from_the_foot_of_its_fall) {
    namespace wa = jage::water;
    a::Engine& e = offline();
    const jage::test::TempDir project_dir = tone_project("audio-fall");
    const std::string& project = project_dir.path();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    jage::spline::link_spline_components();
    wa::link_water_components();
    wa::link_fall_component();
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    const jage::ecs::Entity river = world.create<jage::scene::Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water, wa::WaterFall, a::AudioSource>();
    world.get<jage::scene::LocalToWorld>(river)->value = jage::scene::Mat4::identity();
    jage::spline::Spline& bed = *world.get<jage::spline::Spline>(river);
    bed.points.clear();
    for (const jage::schema::Vec3 q : {jage::schema::Vec3{0, 20, -48}, {0, 20, -24}, {0, 20, 0}, {0, 0, 1}, {0, 0, 25}}) bed.points.push_back(q);
    world.get<wa::Water>(river)->kind = wa::WaterKind::River;
    world.get<wa::Water>(river)->flow_speed = 2;
    world.get<wa::WaterFall>(river)->sound = true;
    a::AudioSource& s = *world.get<a::AudioSource>(river);
    s.clip.id = 0xa1;
    s.loop = true;
    s.spatial_blend = 1;
    s.volume = 0.5f;
    s.play_on_awake = true;
    a::attach_world(world, project);
    const auto hear = [&](float x, bool at_fall) {
        world.get<jage::scene::Transform>(ears)->position = {x, 2, 12};
        world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::translation(x, 2, 12);
        a::host_frame(0.05);
        const a::VoiceState v = e.voice(a::source_voice(world, river.id()));
        wa::FallPlace place;
        JAGE_CHECK(wa::fall_place(world, river, {x, 2, 12}, place) && place.loudness > 0);
        const jage::schema::Vec3 want = at_fall ? place.position : jage::schema::Vec3{};
        const float volume = at_fall ? 0.5f * place.loudness : 0.5f;
        std::printf("    listener at x %.0f: it plays from %.2f %.2f %.2f at %.3f\n", static_cast<double>(x), static_cast<double>(v.position.x), static_cast<double>(v.position.y), static_cast<double>(v.position.z), static_cast<double>(v.volume_scale));
        JAGE_CHECK(v.active && std::fabs(v.position.x - want.x) < 1e-4f && std::fabs(v.position.y - want.y) < 1e-4f && std::fabs(v.position.z - want.z) < 1e-4f && std::fabs(v.volume_scale - volume) < 1e-5f);
        return v;
    };
    const a::VoiceState left = hear(-40, true), right = hear(40, true);
    JAGE_CHECK(right.position.x - left.position.x > 3 && right.position.y < 1);
    world.get<wa::WaterFall>(river)->sound = false;
    (void)hear(40, false);
    // the clip derives on a worker, whose read ends before the folder goes
    a::ClipRef tone = a::source_clip(world, 0xa1);
    std::string error;
    JAGE_CHECK(a::wait_clip(tone, error));
    a::detach_world(world);
    jage::spline::release(world);
    (void)p::remove_directory(project);
}

// Bug: a source asked to play that could not said nothing.
JAGE_TEST(components, a_source_that_cannot_start_warns_once) {
    a::Engine& e = offline();
    const jage::test::TempDir project_dir = tone_project("audio-warn");
    const std::string& project = project_dir.path();
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), "{}\n"));  // its own cold derivation cache
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world, project);
    AudioWarnings warnings;
    const jage::ecs::Entity empty = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(empty)->playing = true;
    for (int i = 0; i < 10; ++i) a::host_frame(0.05);
    std::printf("playing with no clip, 10 frames: %d warnings: %s\n", warnings.count, warnings.last.c_str());
    JAGE_CHECK(warnings.count == 1);
    // tone.wav derives only once released below, so the one-shots meet a deriving clip unless the case waits for it
    struct WorkerHold {
        bool held = true;
        WorkerHold() { a::hold_clip_worker_for_test(true); }
        ~WorkerHold() { release(); }
        void release() { if (held) a::hold_clip_worker_for_test(false); held = false; }
    } hold;
    const jage::ecs::Entity lost = world.create<jage::scene::Transform, a::AudioSource>();
    a::AudioSource& s = *world.get<a::AudioSource>(lost);
    s.clip.id = 0xa1;
    s.bus = jage::schema::intern("no-such-bus");
    s.spatial_blend = 0;
    s.loop = true;
    for (int i = 0; i < 10; ++i) a::host_frame(0.05);
    std::printf("a source on an unknown bus, 10 frames: %d warnings: %s\n", warnings.count, warnings.last.c_str());
    JAGE_CHECK(warnings.count == 2 && e.stats().voices == 1);
    // a loop refused at the voice cap: one warning, no retry each frame
    e.set_max_voices(1);
    const jage::ecs::Entity refused = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(refused)->clip.id = 0xa1;
    world.get<a::AudioSource>(refused)->loop = true;
    world.get<a::AudioSource>(refused)->priority = 200;
    for (int i = 0; i < 10; ++i) a::host_frame(0.05);
    std::printf("a refused loop, 10 frames: %d warnings: %s\n", warnings.count, warnings.last.c_str());
    JAGE_CHECK(warnings.count == 3);
    e.set_max_voices(e.desc().max_voices);
    // a source made without a clip and never asked to play: nothing
    const jage::ecs::Entity carrier = world.create<jage::scene::Transform, a::AudioSource>();
    for (int i = 0; i < 10; ++i) a::host_frame(0.05);
    JAGE_CHECK(warnings.count == 3);
    const jage::core::json::Value report = a::source_report();
    std::printf("the report: %s\n", jage::core::json::write(report).c_str());
    JAGE_CHECK(report.find("started")->as_int() == 1 && report.find("never_started")->as_int() == 3);
    // a stop for an entity that is gone makes no source state; a source stopped before its first read is still seen, and never started
    const JageApi& api = jage::scripting::api();
    const jage::ecs::Entity gone = world.create<jage::scene::Transform, a::AudioSource>();
    world.destroy(gone);
    (void)api.audio_source_pause(jage::scripting::handle(world), gone.id(), 2);
    const jage::ecs::Entity early = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(early)->play_on_awake = false;
    (void)api.audio_source_pause(jage::scripting::handle(world), early.id(), 2);
    a::host_frame(0.05);
    const jage::core::json::Value counted = a::source_report();
    std::printf("after a stop for a destroyed entity and one before a first read: %s\n", jage::core::json::write(counted).c_str());
    JAGE_CHECK(counted.find("never_started")->as_int() == 4 && counted.find("seen")->as_int() == report.find("seen")->as_int() + 1);
    // a one-shot with nothing to play warns once; one on a bus that does not exist warns once per name, as a bus changed under a playing voice does
    (void)api.audio_source_play(jage::scripting::handle(world), carrier.id(), 0, 1, 0);
    (void)api.audio_source_play(jage::scripting::handle(world), carrier.id(), 0, 1, 0);
    std::printf("two one-shots with no clip: %d warnings: %s\n", warnings.count, warnings.last.c_str());
    JAGE_CHECK(warnings.count == 4);
    const jage::ecs::Entity shooter = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(shooter)->clip.id = 0xa1;
    world.get<a::AudioSource>(shooter)->play_on_awake = false;
    world.get<a::AudioSource>(shooter)->spatial_blend = 0;
    world.get<a::AudioSource>(shooter)->bus = jage::schema::intern("no-shot-bus");
    a::host_frame(0.05);
    hold.release();
    a::ClipRef tone = a::source_clip(world, 0xa1);
    std::string error;
    JAGE_CHECK(a::wait_clip(tone, error));
    (void)api.audio_source_play(jage::scripting::handle(world), shooter.id(), 0, 1, 0);
    (void)api.audio_source_play(jage::scripting::handle(world), shooter.id(), 0, 1, 0);
    std::printf("two one-shots on an unknown bus: %d warnings: %s\n", warnings.count, warnings.last.c_str());
    JAGE_CHECK(warnings.count == 5);
    world.advance_tick();
    world.get<a::AudioSource>(lost)->bus = jage::schema::intern("no-later-bus");
    a::host_frame(0.05);
    std::printf("a playing source moved to an unknown bus: %d warnings: %s\n", warnings.count, warnings.last.c_str());
    JAGE_CHECK(warnings.count == 6 && e.active(a::source_voice(world, lost.id())));
    a::detach_world(world);
    e.stop_all();
    e.frame(0.05);  // the stop fades render here, not in the next test's capture
    (void)p::remove_directory(project);
}

// Bug: a one-shot (AudioSources.PlayOneShot) sounded from the source's LocalToWorld of the step before, and its voice never moved with the entity.
JAGE_TEST(components, a_one_shot_starts_where_its_source_is_and_follows_it) {
    a::Engine& e = offline();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world);
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
    const jage::ecs::Entity src = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(src)->spatial_blend = 1;
    world.get<a::AudioSource>(src)->play_on_awake = false;
    const jage::test::TempDir wav_tmp_12("audio-one-shot");
    const std::string wav = wav_tmp_12.child("file.wav");
    std::string error;
    JAGE_CHECK(e.start_capture(wav, error));
    a::host_frame(0.02);
    // a step's script plays the one-shot and moves the source; the transforms and the frame's audio read come after it
    const std::uint64_t clip = a::add_clip_handle(a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i + 1) * 0.06f); }), a::ClipFormat::Float32, "shot", error));
    const a::VoiceHandle shot = a::VoiceHandle::unpack(jage::scripting::api().audio_source_play(jage::scripting::handle(world), src.id(), clip, 1, 0));
    JAGE_CHECK(e.active(shot));
    world.get<jage::scene::LocalToWorld>(src)->value = jage::scene::Mat4::translation(10, 0, 0);
    a::host_frame(0.02);
    std::printf("the one-shot starts at x %g, its source at 10; real after the read: %d\n", static_cast<double>(e.voice(shot).position.x), e.voice(shot).real ? 1 : 0);
    JAGE_CHECK(e.active(shot) && e.voice(shot).position.x == 10.0f && e.voice(shot).real);
    world.get<jage::scene::LocalToWorld>(src)->value = jage::scene::Mat4::translation(20, 0, 0);
    a::host_frame(0.02);
    std::printf("after the source moved to 20 the one-shot is at x %g\n", static_cast<double>(e.voice(shot).position.x));
    JAGE_CHECK(e.active(shot) && e.voice(shot).position.x == 20.0f);
    // a death sound outlives the entity that played it, where it was last placed
    world.destroy(src);
    a::host_frame(0.02);
    JAGE_CHECK(e.active(shot) && e.voice(shot).position.x == 20.0f);
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    std::size_t first = out.samples.size();
    for (std::size_t i = 0; i < out.samples.size(); ++i) if (out.samples[i] != 0.0f) { first = i; break; }
    std::printf("the first sound at frame %zu of the capture: the read's frame spans frames 960 to 1919\n", first / out.channels);
    JAGE_CHECK(first / out.channels >= 960 && first / out.channels < 1920);  // in the samples of the frame whose read started it
    // at the voice cap a held one-shot out of hearing is refused at the call: it never steals the voice the listener hears
    e.stop_all();
    a::PlaybackParams flat;
    flat.spatial = a::SpatialMode::TwoD;
    flat.loop = true;
    const a::VoiceHandle heard = e.play(a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.06f); }), a::ClipFormat::Float32, "heard", error), flat);
    e.set_max_voices(1);
    const jage::ecs::Entity far = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(far)->spatial_blend = 1;
    world.get<a::AudioSource>(far)->max_distance = 50;
    world.get<a::AudioSource>(far)->play_on_awake = false;
    world.get<jage::scene::LocalToWorld>(far)->value = jage::scene::Mat4::translation(1000, 0, 0);
    a::host_frame(0.02);
    const a::VoiceHandle distant = a::VoiceHandle::unpack(jage::scripting::api().audio_source_play(jage::scripting::handle(world), far.id(), clip, 1, 0));
    a::host_frame(0.02);
    std::printf("a far one-shot at the cap of 1: handle %d, the heard loop active %d and real %d\n", distant.valid() ? 1 : 0, e.active(heard) ? 1 : 0, e.voice(heard).real ? 1 : 0);
    JAGE_CHECK(!distant.valid() && e.active(heard) && e.voice(heard).real);
    e.set_max_voices(e.desc().max_voices);
    e.stop_all();
    e.frame(0.02);
    a::release_clip_handle(clip);
    a::detach_world(world);
}

// Bug: AudioSource.IsPlaying stayed false while PlayOneShot clips of the source sounded; it holds until the last one ends.
JAGE_TEST(components, a_source_is_playing_while_a_one_shot_of_it_sounds_until_the_last_ends) {
    a::Engine& e = offline();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world);
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
    const jage::ecs::Entity src = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(src)->spatial_blend = 0;
    world.get<a::AudioSource>(src)->play_on_awake = false;
    a::host_frame(0.02);
    const auto& api = jage::scripting::api();
    auto* const handle = jage::scripting::handle(world);
    const auto playing = [&] { return api.audio_source_state(handle, src.id(), 1) != 0; };
    JAGE_CHECK(!playing());
    std::string error;
    const std::uint64_t shorter = a::add_clip_handle(a::make_clip(pcm(48000, 4800, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i + 1) * 0.06f); }), a::ClipFormat::Float32, "short", error));
    const std::uint64_t longer = a::add_clip_handle(a::make_clip(pcm(48000, 14400, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i + 1) * 0.06f); }), a::ClipFormat::Float32, "long", error));
    const a::VoiceHandle first = a::VoiceHandle::unpack(api.audio_source_play(handle, src.id(), shorter, 1, 0));
    const a::VoiceHandle second = a::VoiceHandle::unpack(api.audio_source_play(handle, src.id(), longer, 1, 0));
    JAGE_CHECK(e.active(first) && e.active(second) && playing());
    int frames_first = 0, frames_second = 0;
    bool every_frame_playing = true;
    for (int i = 0; i < 40 && (e.active(first) || e.active(second)); ++i) {
        a::host_frame(0.02);
        frames_first += e.active(first) ? 1 : 0;
        frames_second += e.active(second) ? 1 : 0;
        every_frame_playing = every_frame_playing && (e.active(first) || e.active(second)) == playing();
    }
    std::printf("one-shots of 0.1 s and 0.3 s: sounded %d and %d frames of 20 ms; IsPlaying followed the last one: %d, after: %d\n", frames_first, frames_second, every_frame_playing ? 1 : 0, playing() ? 1 : 0);
    JAGE_CHECK(frames_first > 0 && frames_second > frames_first && every_frame_playing && !e.active(second) && !playing());
    a::release_clip_handle(shorter);
    a::release_clip_handle(longer);
    a::detach_world(world);
    e.stop_all();
    e.frame(0.02);
}

// Bug: a held one-shot judged silent at the call's stale position (Linear rolloff, out of range) started a frame late with a rise, or leaked when its world went.
JAGE_TEST(components, a_held_one_shot_is_judged_where_its_read_places_it) {
    a::Engine& e = offline();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world);
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
    const auto source = [&](float x) {
        const jage::ecs::Entity src = world.create<jage::scene::Transform, a::AudioSource>();
        a::AudioSource& s = *world.get<a::AudioSource>(src);
        s.spatial_blend = 1;
        s.rolloff = a::SourceRolloff::Linear;
        s.min_distance = 1;
        s.max_distance = 5;
        s.doppler_level = 0;  // the move to the listener is a spawn, not a flight
        s.play_on_awake = false;
        world.get<jage::scene::LocalToWorld>(src)->value = jage::scene::Mat4::translation(x, 0, 0);
        return src;
    };
    const jage::ecs::Entity src = source(100);
    std::string error;
    const std::uint64_t clip = a::add_clip_handle(a::make_clip(pcm(48000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i + 1) * 0.06f); }), a::ClipFormat::Float32, "spawned", error));
    const jage::test::TempDir wav_tmp_13("audio-held-silent");
    const std::string wav = wav_tmp_13.child("file.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    a::host_frame(0.02);
    // spawned out of range in the step, moved beside the listener before the frame's read
    const a::VoiceHandle shot = a::VoiceHandle::unpack(jage::scripting::api().audio_source_play(jage::scripting::handle(world), src.id(), clip, 1, 0));
    world.get<jage::scene::LocalToWorld>(src)->value = jage::scene::Mat4::translation(2, 0, 0);
    a::host_frame(0.02);
    const a::VoiceState placed = e.voice(shot);
    e.stop_capture();
    jage::assets::AudioClip out;
    JAGE_CHECK(read_capture(wav, out));
    std::size_t first = out.samples.size();
    for (std::size_t i = 0; i < out.samples.size(); ++i) if (out.samples[i] != 0.0f) { first = i; break; }
    std::printf("silent at the call, audible at the read: real %d, %.4f s into its clip, first sound at frame %zu (the read's frame starts at 960)\n", placed.real ? 1 : 0, placed.time,
                first / std::max<std::uint32_t>(1, out.channels));
    JAGE_CHECK(e.active(shot) && placed.real);
    JAGE_CHECK(first / out.channels == 960);  // the clip's own first sample at the read's first frame: no rise, not a frame late
    // its world detached before the read: the director's next frame judges it where the call put it, out of hearing, and ends it
    e.stop_all();
    const jage::ecs::Entity other = source(100);
    const a::VoiceHandle orphan = a::VoiceHandle::unpack(jage::scripting::api().audio_source_play(jage::scripting::handle(world), other.id(), clip, 1, 0));
    JAGE_CHECK(e.active(orphan));
    a::detach_world(world);
    e.frame(0.02);
    std::printf("held at x 100 by a detached world, a frame on: active %d, voices %d\n", e.active(orphan) ? 1 : 0, e.stats().voices);
    JAGE_CHECK(!e.active(orphan) && e.stats().voices == 0);
    e.stop_all();
    e.frame(0.02);
    a::release_clip_handle(clip);
}

// Performance (manual 30, "Measured"): a steady frame of 1,000 sources, 64 playing, 16 one-shots, a reverb zone, an occluder and a bus id
// past the small-string buffer allocates nothing in the audio world read or the director.
JAGE_TEST(components, a_steady_frame_of_sources_allocates_nothing) {
    a::Engine& e = offline();
    e.set_max_voices(128);
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world);
    a::BusDesc bus;
    bus.id = "a-bus-whose-name-is-longer-than-any-small-string-buffer";
    (void)e.define_bus(bus);
    std::string error;
    const std::uint64_t clip = a::add_clip_handle(a::make_clip(pcm(48000, 4 * 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.05f); }), a::ClipFormat::Float32, "steady", error));
    const std::uint64_t clip_id = jage::scripting::api().audio_clip_asset(clip);
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
    const jage::ecs::Entity zone = world.create<jage::scene::Transform, a::AudioZone>();
    world.get<jage::scene::LocalToWorld>(zone)->value = jage::scene::Mat4::identity();
    world.get<a::AudioZone>(zone)->shape = a::AudioShape::Sphere;
    world.get<a::AudioZone>(zone)->behaviours = a::kZoneReverb | a::kZoneFilter;
    world.get<a::AudioZone>(zone)->lowpass_hz = 4000;
    const jage::ecs::Entity wall = world.create<jage::scene::Transform, a::AudioOccluder>();
    world.get<jage::scene::LocalToWorld>(wall)->value = jage::scene::Mat4::translation(0, 0, 5);
    std::vector<jage::ecs::Entity> sources;
    for (int i = 0; i < 1000; ++i) {
        const jage::ecs::Entity src = world.create<jage::scene::Transform, a::AudioSource>();
        a::AudioSource& s = *world.get<a::AudioSource>(src);
        s.play_on_awake = false;
        s.clip.id = clip_id;
        s.loop = true;
        s.spatial_blend = 1;
        s.max_distance = 500;
        s.bus = jage::schema::intern(bus.id);
        s.playing = i < 64;
        world.get<jage::scene::LocalToWorld>(src)->value = jage::scene::Mat4::translation(static_cast<float>(i % 40), 0, static_cast<float>(i / 40));
        sources.push_back(src);
    }
    for (int i = 0; i < 10; ++i) {
        const jage::ecs::Entity off = world.create<jage::scene::Transform, a::AudioSource>();
        world.get<a::AudioSource>(off)->play_on_awake = false;
        world.set_enabled(off, false);
    }
    const JageApi& api = jage::scripting::api();
    auto frame = [&](int n) {
        world.advance_tick();
        // the sources move every frame, as a game's do
        for (std::size_t i = 0; i < 64; ++i)
            world.get<jage::scene::LocalToWorld>(sources[i])->value = jage::scene::Mat4::translation(static_cast<float>(i % 40) + 0.01f * static_cast<float>(n), 0, static_cast<float>(i / 40));
        a::host_frame(1.0 / 60);
    };
    for (int n = 0; n < 10; ++n) {
        if (n < 8) for (int k = 0; k < 2; ++k) (void)api.audio_source_play(jage::scripting::handle(world), sources[static_cast<std::size_t>(100 + n * 2 + k)].id(), clip, 1, 0);
        frame(n);
    }
    std::vector<std::int64_t> zone_ns, read_ns;
    zone_ns.reserve(100);
    read_ns.reserve(100);
    // a 30 s clip derives on the clip worker beside the frames, as a clip of an earlier test or of the game's load does
    const jage::test::TempDir beside("audio-steady-beside", false);
    JAGE_CHECK(p::create_directories(beside.path()) && p::write_text(p::join(beside.path(), "project.json"), "{}") &&
               p::write_file(p::join(beside.path(), "long.wav"), jage::assets::encode_wav(pcm(48000, 30 * 48000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.03f); }))));
    a::ClipRef deriving = a::load_clip_file(p::join(beside.path(), "long.wav"), a::ClipPolicy{}, error);
    JAGE_CHECK(deriving != nullptr);
    const bool pending = deriving != nullptr && a::clip_state(*deriving) == a::ClipState::Pending;
    jage::test_alloc::start();
    for (int n = 10; n < 110; ++n) {
        const std::int64_t t0 = p::monotonic_ns();
        frame(n);
        zone_ns.push_back(p::monotonic_ns() - t0);
        // the read alone: the zone audio.worlds without the director's zone inside it
        read_ns.push_back(jage::core::latest_value("audio.worlds", false) - jage::core::latest_value("audio.director", false));
    }
    const jage::test_alloc::Allocations counted = jage::test_alloc::stop();
    const std::uint64_t allocations = counted.thread_count;
    const bool derived = deriving != nullptr && a::wait_clip(deriving, error);
    std::printf("    other threads: %llu allocations in the frames, the clip worker deriving 30 s beside them (pending at the first frame: %s, derived: %s)\n",
                static_cast<unsigned long long>(counted.count - counted.thread_count), pending ? "yes" : "no", derived ? "yes" : "no");
    JAGE_CHECK(pending && derived);
    std::sort(zone_ns.begin(), zone_ns.end());
    std::sort(read_ns.begin(), read_ns.end());
    const a::Stats st = e.stats();
    std::printf("1000 sources and 10 disabled, %d voices (%d real), 16 one-shots: host frame median %.1f us (offline mixing included), the read alone %.1f us, %llu allocations in 100 frames on their thread\n",
                st.voices, st.real, static_cast<double>(zone_ns[50]) / 1000.0, static_cast<double>(read_ns[50]) / 1000.0, static_cast<unsigned long long>(allocations));
    JAGE_CHECK(st.voices == 80);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
    else std::printf("    %s: the allocation assertion skipped\n", jage::test_alloc::not_counted());
    a::detach_world(world);
    a::release_clip_handle(clip);
    e.set_max_voices(e.desc().max_voices);
}

// Bug: a script's audio call from a job worker or a task held only the ABI's lock and ran the director beside the host's frame (the thread sanitizer names it).
JAGE_TEST(components, a_script_thread_and_the_host_frame_take_the_director_in_turn) {
    a::Engine& e = offline();
    jage::ecs::World world;
    a::link_components();
    a::attach_world(world);
    const JageApi& api = jage::scripting::api();
    std::atomic<bool> done{false};
    jage::platform::ThreadHandle script;
    struct Arg { const JageApi* api; std::atomic<bool>* done; } arg{&api, &done};
    JAGE_CHECK(jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Work, jage::platform::kJobWorkerStackBytes, [](void* p) {
        auto* x = static_cast<Arg*>(p);
        for (int i = 0; i < 2000; ++i) (void)x->api->audio_control(JAGE_AUDIO_CONTROL_FRAME, 1.0 / 60);
        x->done->store(true);
    }, &arg, script));
    int frames = 0;
    while (!done.load() || frames < 2000) { a::host_frame(1.0 / 60); ++frames; }
    jage::platform::join_thread(script);
    a::detach_world(world);
    JAGE_CHECK(e.running() && frames >= 2000);
}

// Bug: the audio worlds were found by address and a destroyed world kept its queries and voices, so a world built there attached to nothing and the voices played on.
JAGE_TEST(components, a_world_built_at_a_destroyed_worlds_address_starts_without_its_voices) {
    a::Engine& e = offline();
    const jage::test::TempDir project_tmp_14("audio-address", false);
    const std::string& project = project_tmp_14.path();
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    JAGE_CHECK(p::write_file(p::join(project, "assets/tone.wav"), jage::assets::encode_wav(pcm(48000, 48000, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.06f); }))));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "type": "audio"}]})"));
    jage::scene::link_builtin_components();
    a::link_components();
    auto speaker = [&](jage::ecs::World& w, bool playing) {
        const jage::ecs::Entity src = w.create<jage::scene::Transform, a::AudioSource>();
        const jage::ecs::Entity ears = w.create<jage::scene::Transform, a::AudioListener>();
        a::AudioSource& s = *w.get<a::AudioSource>(src);
        s.clip.id = 0xa1;
        s.loop = true;
        s.playing = playing;
        s.play_on_awake = false;
        w.get<jage::scene::LocalToWorld>(src)->value = jage::scene::Mat4::translation(4, 0, 0);
        w.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::identity();
        return src;
    };
    alignas(jage::ecs::World) unsigned char storage[sizeof(jage::ecs::World)];
    jage::ecs::World* first = new (storage) jage::ecs::World;
    const jage::ecs::Entity src = speaker(*first, true);
    a::attach_world(*first, project);
    a::host_frame(0.05);
    a::host_frame(0.05);
    const a::VoiceHandle voice = a::source_voice(*first, src.id());
    JAGE_CHECK(e.active(voice) && e.stats().voices == 1);
    first->~World();
    JAGE_CHECK(!e.active(voice));  // the world took its voices along
    jage::ecs::World* second = new (storage) jage::ecs::World;
    const jage::ecs::Entity again = speaker(*second, false);
    JAGE_CHECK(again.id() == src.id());
    a::attach_world(*second, project);
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 0);
    second->get<a::AudioSource>(again)->playing = true;
    a::host_frame(0.05);
    a::host_frame(0.05);
    JAGE_CHECK(e.stats().voices == 1 && e.active(a::source_voice(*second, again.id())));
    a::detach_world(*second);
    second->~World();
    (void)p::remove_directory(project);
}

namespace {
// Whole frames at 48000 per second as nanoseconds, rounded down: the null device's own timeline
std::int64_t ns_at_48k(std::uint64_t frames) {
    return static_cast<std::int64_t>(frames / 48000) * 1'000'000'000LL + static_cast<std::int64_t>(frames % 48000) * 1'000'000'000LL / 48000;
}

// The render function of the null device tests: notes every period's size, time and output time, and stalls the device thread once, inside a chosen call
struct DeviceProbe {
    static constexpr std::uint32_t kMax = 2048;
    std::int64_t stall_ns = 0;              // how long the thread does not run
    std::uint32_t stall_call = 0;           // inside which call
    std::atomic<std::uint32_t> calls{0};    // periods rendered; the arrays are complete up to it once the device has stopped
    std::atomic<std::uint64_t> frames{0};
    std::atomic<std::int64_t> start_ns{0};  // the device's own start, from the first call's output time
    std::uint32_t size[kMax] = {};
    std::int64_t at_ns[kMax] = {};
    std::int64_t output_ns[kMax] = {};
};

void probe_render(void* user, float* out, std::uint32_t n, std::uint32_t channels, std::int64_t output_ns) {
    DeviceProbe& s = *static_cast<DeviceProbe*>(user);
    const std::uint32_t k = s.calls.load(std::memory_order_relaxed);
    const std::int64_t now = p::monotonic_ns();
    if (k == 0) s.start_ns.store(output_ns - ns_at_48k(n), std::memory_order_relaxed);
    if (k < DeviceProbe::kMax) {
        s.size[k] = n;
        s.at_ns[k] = now;
        s.output_ns[k] = output_ns;
    }
    for (std::uint32_t i = 0; i < n * channels; ++i) out[i] = 0;
    s.frames.fetch_add(n);
    if (k == s.stall_call && s.stall_ns > 0) p::sleep_ns(s.stall_ns);
    s.calls.store(k + 1, std::memory_order_release);
}

std::unique_ptr<a::Device> open_probe_device(DeviceProbe& probe) {
    a::DeviceDesc d;
    d.backend = "null";
    d.period_frames = 256;
    std::string error;
    std::unique_ptr<a::Device> dev = a::open_device(d, &probe_render, &probe, error);
    JAGE_CHECK(dev != nullptr && dev->start(error));
    return dev;
}

// Every period full, each output time where the frames before it put it (but after `skipped_after`, ~0u for none) and none rendered before its time
// on the clock, which starts one period before the first output time.
void check_timeline(const DeviceProbe& s, std::uint32_t calls, std::uint32_t skipped_after) {
    bool sizes = true, steps = true, early = false;
    for (std::uint32_t k = 0; k < calls; ++k) {
        sizes = sizes && s.size[k] == 256;
        if (k + 1 < calls && k != skipped_after) steps = steps && s.output_ns[k + 1] - s.output_ns[k] == ns_at_48k((k + 2) * 256ull) - ns_at_48k((k + 1) * 256ull);
        early = early || s.at_ns[k] < s.output_ns[0] - ns_at_48k(256) + ns_at_48k(k * 256ull);
    }
    JAGE_CHECK(sizes);  // no period short or doubled
    JAGE_CHECK(steps);  // no gap and no overlap between the output times of two periods
    JAGE_CHECK(!early);  // a device does not consume faster than its rate
}
}  // namespace

JAGE_TEST(devices, the_null_device_catches_up_after_a_thread_stall) {
    // the thread does not run for 150 ms inside its 20th period, as one starved by an encode does not: the periods owed follow back to back on the
    // timeline, none dropped or doubled (a fixed block per wake gave up everything past 8 periods)
    constexpr std::uint32_t kStallCall = 20, kCalls = 200;
    // a miss runs the whole stall again on a new device
    jage::test::timing_holds("audio.devices stall catch-up", "the owed periods within 50 ms and on the clock again at the end within 50 ms", [&] {
        auto probe = std::make_unique<DeviceProbe>();
        probe->stall_call = kStallCall;
        probe->stall_ns = 150'000'000;
        auto dev = open_probe_device(*probe);
        const std::int64_t until = p::monotonic_ns() + 10'000'000'000;
        while (probe->calls.load(std::memory_order_acquire) < kCalls && p::monotonic_ns() < until) p::sleep_ns(5'000'000);
        dev->stop();
        const std::uint32_t calls = probe->calls.load();
        JAGE_CHECK(calls >= kCalls);
        check_timeline(*probe, std::min(calls, DeviceProbe::kMax), ~0u);
        JAGE_CHECK(probe->at_ns[kStallCall + 1] - probe->at_ns[kStallCall] >= 150'000'000);
        // the 28 periods owed come in a burst (a real-time pace would take 150 ms) and the device is on its clock again at the end
        const std::int64_t burst = probe->at_ns[kStallCall + 26] - probe->at_ns[kStallCall + 1];
        const std::int64_t late = probe->at_ns[kCalls - 1] - (probe->output_ns[0] - ns_at_48k(256) + ns_at_48k((kCalls - 1) * 256ull));
        char figures[96];
        std::snprintf(figures, sizeof figures, "burst of 25 periods %.1f ms, %.1f ms behind its clock at the end", static_cast<double>(burst) / 1e6, static_cast<double>(late) / 1e6);
        return jage::test::TimingMeasure{burst < 50'000'000 && late < 50'000'000, figures};
    });
}

JAGE_TEST(devices, the_null_device_gives_up_a_stall_beyond_its_catch_up_limit) {
    // 1.2 s of no thread: the second the device may owe (its limit, device.cpp) comes in a burst, the rest is skipped and the output times jump once
    constexpr std::uint32_t kStallCall = 5, kCalls = 330;
    constexpr std::int64_t kStallNs = 1'200'000'000, kLimitNs = 1'000'000'000;
    // a miss runs the whole stall again on a new device
    jage::test::timing_bound("audio.devices catch-up burst", jage::test::Bound::AtLeast, 150, "periods within 2 ms of each other", [&] {
        auto probe = std::make_unique<DeviceProbe>();
        probe->stall_call = kStallCall;
        probe->stall_ns = kStallNs;
        auto dev = open_probe_device(*probe);
        const std::int64_t until = p::monotonic_ns() + 15'000'000'000;
        while (probe->calls.load(std::memory_order_acquire) < kCalls && p::monotonic_ns() < until) p::sleep_ns(5'000'000);
        dev->stop();
        const std::uint32_t calls = probe->calls.load();
        JAGE_CHECK(calls >= kCalls);
        check_timeline(*probe, std::min(calls, DeviceProbe::kMax), kStallCall);
        JAGE_CHECK(probe->output_ns[kStallCall + 1] - probe->output_ns[kStallCall] >= kStallNs - kLimitNs - 1'000'000);
        std::uint32_t burst = 0;  // the periods after the stall that follow each other within 2 ms: at most the limit's worth, 187 of them
        for (std::uint32_t k = kStallCall + 1; k + 1 < calls && k + 1 < DeviceProbe::kMax && probe->at_ns[k + 1] - probe->at_ns[k] < 2'000'000; ++k) ++burst;
        JAGE_CHECK(burst <= 190);
        return static_cast<double>(burst);
    });
}

namespace {
// An endpoint that opens and starts but never calls back, as a closed laptop's speakers did on the Mac runner
class StalledDevice final : public a::Device {
public:
    bool start(std::string&) override { return true; }
    void stop() noexcept override {}
    a::DeviceInfo info() const override {
        a::DeviceInfo i;
        i.backend = "stalled";
        i.name = "Zoey's Pods";
        i.period_frames = 256;
        i.buffer_frames = 256;
        return i;
    }
};
std::unique_ptr<a::Device> make_stalled(const a::DeviceDesc&, a::RenderFn, void*, std::string&) { return std::make_unique<StalledDevice>(); }
#if defined(__APPLE__)
constexpr const char* kNativeBackend = "coreaudio";
#elif defined(_WIN32)
constexpr const char* kNativeBackend = "wasapi";
#else
constexpr const char* kNativeBackend = "alsa";
#endif
}  // namespace

#if defined(__linux__) && !defined(__ANDROID__)
// Linux's sound server through a stand-in libpulse: it is the first choice, a lost server is waited for and found again, without one the next device opens.
JAGE_TEST(pulse_device, the_sound_server_is_the_first_choice_and_comes_back) {
    std::atomic<std::uint64_t> frames{0};
    const auto render = [](void* user, float* out, std::uint32_t n, std::uint32_t channels, std::int64_t) {
        std::fill(out, out + static_cast<std::size_t>(n) * channels, 0.0f);
        static_cast<std::atomic<std::uint64_t>*>(user)->fetch_add(n);
    };
    const std::vector<std::string> names = a::device_backends();
    JAGE_CHECK(std::find(names.begin(), names.end(), "pulse") < std::find(names.begin(), names.end(), "alsa") && std::find(names.begin(), names.end(), "alsa") != names.end());
    std::string error;
    {
        const std::unique_ptr<a::Device> d = a::open_device({}, render, &frames, error);
        JAGE_CHECK(d != nullptr && d->info().backend == "pulse" && d->start(error));
        if (d == nullptr) return;
        // the stand-in ends the first connection after 50 ms of sound: the device says so and is alive again on the second
        bool lost = false;
        const jage::test::HangDeadline hang;
        while (hang.open() && !lost) { p::sleep_ns(1'000'000); lost = !d->alive(); }
        while (hang.open() && !d->alive()) p::sleep_ns(1'000'000);
        const std::uint64_t at = frames.load();
        while (hang.open() && frames.load() < at + 4800) p::sleep_ns(1'000'000);
        JAGE_CHECK(lost && d->alive() && frames.load() >= at + 4800);
        d->stop();
    }
    JAGE_CHECK(p::set_env("FAKE_PULSE", "none"));
    const std::unique_ptr<a::Device> next = a::open_device({}, render, &frames, error);
    JAGE_CHECK(next != nullptr && next->info().backend != "pulse");
    JAGE_CHECK(a::open_device({.backend = "pulse"}, render, &frames, error) == nullptr && error.find("no PulseAudio or PipeWire server: Connection refused") != std::string::npos);
    JAGE_CHECK(p::unset_env("FAKE_PULSE"));
}

// Bug: a 5.1 sink got a stereo stream, and one of six channels without a map lay in the server's order, the surrounds before the centre.
JAGE_TEST(pulse_device, the_stream_takes_its_sinks_layout_in_wave_order) {
    const auto render = [](void*, float* out, std::uint32_t n, std::uint32_t channels, std::int64_t) { std::fill(out, out + static_cast<std::size_t>(n) * channels, 0.0f); };
    struct Case { const char* sink; std::uint32_t channels; std::array<int, 8> positions; };
    // pa_channel_position_t: front 1 and 2, centre 3, rear 5 and 6, LFE 7, side 10 and 11
    for (const Case& c : {Case{"6", 6, {1, 2, 3, 7, 10, 11, -1, -1}}, Case{"8", 8, {1, 2, 3, 7, 5, 6, 10, 11}}, Case{"2", 2, {1, 2, -1, -1, -1, -1, -1, -1}}}) {
        JAGE_CHECK(p::set_env("FAKE_PULSE_SINK", c.sink));
        std::string error;
        std::unique_ptr<a::Device> d = a::open_device({.backend = "pulse"}, render, nullptr, error);
        if (d == nullptr) d = a::open_device({.backend = "pulse"}, render, nullptr, error);  // the stand-in refuses one open after its first
        JAGE_CHECK(d != nullptr && d->info().channels == c.channels);
        void* lib = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_NOLOAD);
        const auto position = lib != nullptr ? reinterpret_cast<int (*)(int)>(dlsym(lib, "fake_pulse_position")) : nullptr;
        JAGE_CHECK(position != nullptr);
        for (std::size_t i = 0; i < 8 && position != nullptr; ++i) JAGE_CHECK(position(static_cast<int>(i)) == c.positions[i]);
    }
    JAGE_CHECK(p::unset_env("FAKE_PULSE_SINK"));
}

// libasound's own report of a failed open is the device's error and never reaches stderr.
JAGE_TEST(pulse_device, capture_starts_explicitly_and_restarts_after_an_overrun) {
    auto input = jage::audio::open_microphone("jage-capture");
    std::array<float, 4096> samples{};
    JAGE_CHECK(input && input->state() == jage::audio::InputState::Ready);
    JAGE_CHECK(input->read(samples) == 1 && samples[0] == 0.25f);
    JAGE_CHECK(input->read(samples) == 0);
    JAGE_CHECK(input->read(samples) == 1 && input->state() == jage::audio::InputState::Ready);
}

JAGE_TEST(pulse_device, alsas_messages_become_the_error) {
    const auto render = [](void*, float* out, std::uint32_t n, std::uint32_t channels, std::int64_t) { std::fill(out, out + static_cast<std::size_t>(n) * channels, 0.0f); };
    std::string error;
    const std::unique_ptr<a::Device> d = a::open_device({.backend = "alsa"}, render, nullptr, error);
    std::printf("    alsa: %s\n", error.c_str());
    JAGE_CHECK(d == nullptr && error == "alsa: the default PCM did not open: Unknown PCM default");
    void* lib = dlopen("libasound.so.2", RTLD_NOW | RTLD_NOLOAD);
    const auto printed = lib != nullptr ? reinterpret_cast<int (*)()>(dlsym(lib, "fake_alsa_printed")) : nullptr;
    JAGE_CHECK(printed != nullptr && printed() == 0);
}
#endif

JAGE_TEST(stalled_device, a_device_without_callbacks_hands_over_to_the_null_device) {
    // in place of the platform's own backend (this process only): the engine's automatic choice opens it
    a::register_device_backend(kNativeBackend, &make_stalled, true);
    a::Engine& e = a::engine();
    a::EngineDesc d;
    d.device = kNativeBackend;
    std::string error;
    JAGE_CHECK(!e.start(d, error) && !e.running() && error.starts_with("stalled ran no output callback") && error.find("Zoey") == std::string::npos);
    d.device.clear();
    error.clear();
    jage::core::keep_recent_lines({});
    const std::uint64_t first = jage::core::recent_line_count();
    JAGE_CHECK(e.start(d, error) && e.running() && e.device_info().backend == "null");
    jage::core::stop_recent_lines();
    // a crash report's lines say that the device was silent, not whose it is
    int silent = 0, named = 0;
    for (std::uint64_t n = first; n < jage::core::recent_line_count(); ++n) {
        jage::core::RecentLine l;
        if (!jage::core::recent_line(n, l)) continue;
        const std::string_view text(l.text, l.text_size);
        silent += text.starts_with("stalled (<device>) ran no output callback") ? 1 : 0;
        named += text.find("Zoey") != std::string_view::npos ? 1 : 0;
    }
    JAGE_CHECK(silent == 1 && named == 0);
    // the null device starts voices, which the stalled one never would
    const a::ClipRef clip = a::make_clip(pcm(48000, 480, [](std::size_t) { return 0.0f; }), a::ClipFormat::Pcm16, "silence", error);
    a::PlaybackParams pp;
    pp.spatial = a::SpatialMode::TwoD;
    const std::int64_t before = e.last_start_latency_ns();
    (void)e.play(clip, pp);
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000;  // a hang deadline: the loop ends at the first latency
    while (e.last_start_latency_ns() == before && p::monotonic_ns() < until) {
        e.frame(0.002);
        p::sleep_ns(2'000'000);
    }
    JAGE_CHECK(e.last_start_latency_ns() != before);
    e.stop();
}

namespace {
std::int64_t g_stamp_back_ns = 0;

// A pulled device that stamps every block with an output time of its own: a time in the past, as a starved device thread does for the periods it owes, or 0 when it cannot tell
class StampedDevice final : public a::Device {
public:
    StampedDevice(a::RenderFn render, void* user) : render_(render), user_(user) {}
    bool start(std::string&) override { return true; }
    void stop() noexcept override {}
    a::DeviceInfo info() const override {
        a::DeviceInfo i;
        i.backend = "stamped";
        i.name = "stamped blocks";
        i.period_frames = 256;
        i.buffer_frames = 256;
        return i;
    }
    bool pulled() const noexcept override { return true; }
    void pull(std::uint32_t frames) noexcept override {
        std::vector<float> block(static_cast<std::size_t>(frames) * 2, 0.0f);
        render_(user_, block.data(), frames, 2, g_stamp_back_ns == 0 ? 0 : p::monotonic_ns() - g_stamp_back_ns);
    }

private:
    a::RenderFn render_;
    void* user_;
};
std::unique_ptr<a::Device> make_stamped(const a::DeviceDesc&, a::RenderFn render, void* user, std::string&) { return std::make_unique<StampedDevice>(render, user); }

a::Engine& stamped_engine(std::int64_t stamp_back_ns) {
    a::register_device_backend("stamped", &make_stamped, false);
    g_stamp_back_ns = stamp_back_ns;
    a::Engine& e = a::engine();
    a::EngineDesc d;
    d.device = "stamped";
    std::string error;
    JAGE_CHECK(e.start(d, error));
    e.reset();
    return e;
}
}  // namespace

JAGE_TEST(devices, a_block_stamped_before_its_play_reports_the_wait_for_the_callback) {
    // a device late for its periods stamps the ones it owes in the past: the play is heard no earlier than the callback that applied it
    a::Engine& e = stamped_engine(1'000'000'000);
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.0f; }), a::ClipFormat::Pcm16, "silence", error);
    a::PlaybackParams pp;
    pp.spatial = a::SpatialMode::TwoD;
    const std::int64_t before = e.last_start_latency_ns();
    const a::VoiceHandle v = e.play(clip, pp);
    e.frame(0.05);
    JAGE_CHECK(e.active(v));
    const std::int64_t latency = e.last_start_latency_ns();
    JAGE_CHECK(latency != before && latency > 0);
    e.stop();
}

JAGE_TEST(devices, a_device_that_cannot_tell_its_output_time_reports_no_start_latency) {
    // output time 0 stays 0 for a voice that starts inside its block too, where the offset alone made a latency of minus the uptime
    a::Engine& e = stamped_engine(0);
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.0f; }), a::ClipFormat::Pcm16, "silence", error);
    a::PlaybackParams pp;
    pp.spatial = a::SpatialMode::TwoD;
    a::PlayOptions later;
    later.delay = 0.01;
    const std::int64_t before = e.last_start_latency_ns();
    const a::VoiceHandle v = e.play(clip, pp, later);
    e.frame(0.05);
    JAGE_CHECK(e.active(v));
    JAGE_CHECK(e.last_start_latency_ns() == before);
    e.stop();
}

namespace {
// A system device that takes its time to open, or refuses: it opens once the gate is up (at most 10 s, a hang deadline)
std::atomic<bool> g_open_gate{false};
std::atomic<bool> g_open_refuses{false};
std::atomic<int> g_slow_dropped{0};
class SlowDevice final : public a::Device {
public:
    explicit SlowDevice(std::unique_ptr<a::Device> inner) : inner_(std::move(inner)) {}
    ~SlowDevice() override { g_slow_dropped.fetch_add(1); }
    bool start(std::string& error) override { return inner_->start(error); }
    void stop() noexcept override { inner_->stop(); }
    a::DeviceInfo info() const override { return inner_->info(); }
    bool pulled() const noexcept override { return true; }
    void pull(std::uint32_t frames) noexcept override { inner_->pull(frames); }

private:
    std::unique_ptr<a::Device> inner_;
};
std::unique_ptr<a::Device> make_slow(const a::DeviceDesc&, a::RenderFn render, void* user, std::string& error) {
    const std::int64_t until = p::monotonic_ns() + 10'000'000'000;
    while (!g_open_gate.load() && p::monotonic_ns() < until) p::sleep_ns(1'000'000);
    if (g_open_refuses.load()) { error = "the stand-in refuses"; return nullptr; }
    return std::make_unique<SlowDevice>(make_stamped({}, render, user, error));
}

a::Engine& slow_engine() {
    a::register_device_backend("slow-open", &make_slow, false);
    g_stamp_back_ns = 0;
    g_open_gate.store(false);
    g_open_refuses.store(false);
    a::Engine& e = a::engine();
    e.stop();
    e.reset();
    return e;
}
a::EngineDesc slow_desc() {
    a::EngineDesc d;
    d.device = "slow-open";
    return d;
}
// director frames until the open ended and was taken (a hang deadline of 10 s)
void until_taken(a::Engine& e) {
    const std::int64_t until = p::monotonic_ns() + 10'000'000'000;
    while (e.opening() && p::monotonic_ns() < until) {
        e.frame(0.0);
        p::sleep_ns(1'000'000);
    }
}
}  // namespace

JAGE_TEST(devices, a_device_opened_beside_returns_at_once_and_takes_the_voices_played_while_it_opened) {
    a::Engine& e = slow_engine();
    std::string backend;
    const std::int64_t asked = p::monotonic_ns();
    e.start_beside(slow_desc(), [&](const a::DeviceInfo* opened, const std::string&) { backend = opened != nullptr ? opened->backend : "none"; });
    const double returned_ms = static_cast<double>(p::monotonic_ns() - asked) / 1e6;
    std::string error;
    // it returned with the open still held at the gate; a game's audio call meanwhile starts no second device
    JAGE_CHECK(e.opening() && !e.running() && a::ensure_started(error));
    const a::ClipRef clip = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.0f; }), a::ClipFormat::Pcm16, "silence", error);
    a::PlaybackParams pp;
    pp.spatial = a::SpatialMode::TwoD;
    pp.loop = true;
    const a::VoiceHandle v = e.play(clip, pp);
    e.frame(0.05);
    JAGE_CHECK(e.active(v) && e.stats().real == 0 && e.opening());
    g_open_gate.store(true);
    until_taken(e);
    e.frame(0.05);
    std::printf("start_beside returned in %.2f ms with the open held; opened %s, running %d, real voices %d\n", returned_ms, backend.c_str(), e.running() ? 1 : 0, e.stats().real);
    JAGE_CHECK(backend == "stamped" && e.running() && !e.opening() && e.active(v) && e.stats().real == 1);
    e.stop();

    // a refusal ends the open: no device, no second try from a game's call, which names the reason
    g_open_gate.store(false);
    g_open_refuses.store(true);
    e.reset();
    e.start_beside(slow_desc(), [&](const a::DeviceInfo* opened, const std::string&) { backend = opened != nullptr ? opened->backend : "none"; });
    g_open_gate.store(true);
    until_taken(e);
    JAGE_CHECK(backend == "none" && !e.running() && a::run_without_audio() && !a::ensure_started(error) && error.find("the stand-in refuses") != std::string::npos);
    a::set_run_without_audio(false);
    g_open_refuses.store(false);
}

// Bug: a generator started in the game's first frame was refused while the device opened, and stayed silent.
JAGE_TEST(devices, a_generator_played_while_the_device_opens_sounds_once_it_is_taken) {
    a::Engine& e = slow_engine();
    e.start_beside(slow_desc());
    const auto asked = std::make_shared<std::atomic<std::uint32_t>>(0);
    const auto fill = [asked](std::span<float> samples, std::uint64_t, std::uint32_t rate) {
        asked->store(rate);
        std::fill(samples.begin(), samples.end(), 0.25f);
    };
    const a::VoiceHandle v = e.play_stream(fill, 1);
    e.frame(0.05);
    JAGE_CHECK(v.valid() && e.active(v) && e.opening() && asked->load() == 0);
    g_open_gate.store(true);
    until_taken(e);
    float loudest = 0;
    std::uint32_t rate = 0, channels = 0;
    std::string error;
    JAGE_CHECK(e.start_tap([&](std::span<const float> pcm) { for (const float x : pcm) loudest = std::max(loudest, std::fabs(x)); }, rate, channels, error));
    const std::int64_t until = p::monotonic_ns() + 10'000'000'000;
    while (loudest < 0.1f && p::monotonic_ns() < until) {
        e.frame(0.005);
        p::sleep_ns(1'000'000);
    }
    e.stop_tap();
    std::printf("    a generator played during the open: loudest %.3f, asked at %u Hz of %u\n", static_cast<double>(loudest), asked->load(), rate);
    JAGE_CHECK(loudest > 0.1f && asked->load() == rate && e.active(v));
    e.stop();

    // a stop before the device is there lets the callback go without a call
    g_open_gate.store(false);
    e.reset();
    e.start_beside(slow_desc());
    const auto kept = std::make_shared<int>(0);
    const a::VoiceHandle held = e.play_stream([kept](std::span<float>, std::uint64_t, std::uint32_t) { ++*kept; }, 1);
    JAGE_CHECK(held.valid() && kept.use_count() == 2);
    const int dropped = g_slow_dropped.load();
    e.stop();
    JAGE_CHECK(kept.use_count() == 1 && *kept == 0);
    g_open_gate.store(true);
    while (g_slow_dropped.load() == dropped && p::monotonic_ns() < until + 10'000'000'000) p::sleep_ns(1'000'000);  // the detached open ends before the next test
}

JAGE_TEST(devices, music_delays_and_held_shots_played_while_the_device_opens_keep_their_start) {
    a::Engine& e = slow_engine();
    e.start_beside(slow_desc());
    std::string error;
    const a::ClipRef second = a::make_clip(pcm(48000, 48000, [](std::size_t) { return 0.0f; }), a::ClipFormat::Pcm16, "second", error);
    a::PlaybackParams pp;
    pp.spatial = a::SpatialMode::TwoD;
    // music started before any frame, as a scene's Awake does
    a::MusicTrackDesc t;
    t.id = "opening.theme";
    a::Stem stem;
    stem.id = "theme";
    stem.clip = second;
    t.stems.push_back(stem);
    e.music().play(e.define_track(t), 0);
    // a delayed one-shot: its delay counts on the director's clock from the call
    a::PlayOptions later;
    later.delay = 0.3;
    const a::VoiceHandle delayed = e.play(second, pp, later);
    // a held one-shot with a delay, released a frame later: its delay counts from the call, not from the release
    a::PlayOptions held = later;
    held.hold = true;
    const a::VoiceHandle shot = e.play(second, pp, held);
    e.frame(0.1);
    JAGE_CHECK(e.start_held(shot));
    e.frame(0.1);
    const double delayed_waiting = e.voice(delayed).time;
    e.frame(0.15);
    const double delayed_running = e.voice(delayed).time, shot_running = e.voice(shot).time;
    g_open_gate.store(true);
    until_taken(e);
    for (int k = 0; k < 4; ++k) e.frame(0.05);
    const bool theme = e.music().stem_playing("theme");
    std::printf("while opening: the delayed shot at %.3f s after 0.2 s, %.3f s after 0.35 s, the held one at %.3f s; after the open the theme plays %d\n", delayed_waiting, delayed_running,
                shot_running, theme ? 1 : 0);
    JAGE_CHECK(delayed_waiting == 0 && delayed_running > 0.04 && delayed_running < 0.06);
    JAGE_CHECK(shot_running > 0.04 && shot_running < 0.06);
    JAGE_CHECK(e.running() && theme);
    e.stop();
}

JAGE_TEST(devices, a_stop_during_an_open_that_does_not_return_ends_at_once) {
    a::Engine& e = slow_engine();
    g_slow_dropped.store(0);
    std::atomic<bool> told{false};
    // the stand-in's open ignores the cancel: it returns only when the gate goes up
    e.start_beside(slow_desc(), [&](const a::DeviceInfo*, const std::string&) { told.store(true); });
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm(48000, 4800, [](std::size_t) { return 0.0f; }), a::ClipFormat::Pcm16, "short", error);
    a::PlaybackParams pp;
    pp.spatial = a::SpatialMode::TwoD;
    const a::VoiceHandle v = e.play(clip, pp);
    e.stop();
    const bool still_blocked = !g_open_gate.load();
    JAGE_CHECK(still_blocked && !e.running() && !e.opening() && !e.active(v));
    g_open_gate.store(true);
    const std::int64_t until = p::monotonic_ns() + 10'000'000'000;
    while (g_slow_dropped.load() == 0 && p::monotonic_ns() < until) p::sleep_ns(1'000'000);
    std::printf("stop returned with the open blocked %d; the device opened afterwards was dropped %d, the caller told %d\n", still_blocked ? 1 : 0, g_slow_dropped.load(), told.load() ? 1 : 0);
    JAGE_CHECK(g_slow_dropped.load() == 1 && !told.load() && !e.running());
}

JAGE_TEST(documents, mixer_documents_round_trip_and_snapshots_transition) {
    a::Engine& e = offline();
    jage::core::json::Value doc;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(R"({"format": "jage-audio-mixer", "version": 1,
        "buses": [{"id": "music", "parent": "master", "volume": 0.9},
                  {"id": "voice", "parent": "master", "ducks": [{"target": "music", "duck_to": 0.25, "attack": 0.1, "hold": 0.2, "release": 0.5}]}],
        "snapshots": [{"name": "Calm", "buses": []}, {"name": "Paused", "buses": [{"bus": "music", "volume_db": -12, "lowpass_hz": 800}]}],
        "start_snapshot": "Calm"})", doc, pe));
    std::string error;
    JAGE_CHECK(e.load_mixer(doc, error));
    const jage::core::json::Value written = e.mixer_json();
    e.reset();
    JAGE_CHECK(e.load_mixer(written, error));
    JAGE_CHECK(jage::core::json::write(e.mixer_json()) == jage::core::json::write(written));
    JAGE_CHECK(e.transition_to("Paused", 1));
    e.frame(0.5);
    const a::BusState music = e.buses()[e.find_bus("music")];
    JAGE_CHECK(std::fabs(music.snapshot_db + 6) < 0.01f);  // halfway in dB
    e.frame(0.6);
    JAGE_CHECK(std::fabs(e.buses()[e.find_bus("music")].snapshot_db + 12) < 0.01f);
    JAGE_CHECK(e.active_snapshot() == "Paused");
}

// Bug: a quality tier that set only one audio key pinned the other key across an editor reload.
JAGE_TEST(documents, editing_an_audio_setting_outside_the_active_tier_survives_editor_reload) {
    namespace j = jage::core::json;
    a::set_run_without_audio(false);
    a::Engine& e = a::engine();
    e.stop();
    const jage::test::TempDir dir("audio-tier-other-key", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "AudioTierEdit", error));
    jage::scene::Project proj;
    JAGE_CHECK(proj.open(dir.path(), error));
    j::Value audio_s, quality_s;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"convolution": true, "reverb_slots": 4})", audio_s, pe));
    JAGE_CHECK(j::parse(R"({"tiers": {"conv_only": {"audio.convolution": false}, "slots_only": {"audio.reverb_slots": 2}}})", quality_s, pe));
    proj.settings().set("audio", audio_s);
    proj.settings().set("quality", quality_s);
    JAGE_CHECK(jage::scene::load_project(jage::scene::ProjectHost::Editor, proj).empty());
    JAGE_CHECK(a::ensure_started(error) && e.running());
    a::apply_quality_tier(proj.settings(), "conv_only");
    audio_s.set("reverb_slots", j::Value(static_cast<std::int64_t>(6)));
    proj.settings().set("audio", audio_s);
    JAGE_CHECK(jage::scene::load_project(jage::scene::ProjectHost::Editor, proj).empty());
    JAGE_CHECK(e.running() && !e.convolution() && e.desc().reverb_slots == 6 && e.impl().slot_limit == a::kMaxReverbSlots);

    a::apply_quality_tier(proj.settings(), "slots_only");
    audio_s.set("convolution", j::Value(false));
    proj.settings().set("audio", audio_s);
    JAGE_CHECK(jage::scene::load_project(jage::scene::ProjectHost::Editor, proj).empty());
    JAGE_CHECK(e.running() && !e.convolution() && e.impl().slot_limit == 2);

    jage::scene::unload_project();
    e.stop();
}

// Bug: switching projects with unchanged settings.audio or on a non-editor host, or unloading, kept the old tier's audio limits.
JAGE_TEST(documents, switching_projects_or_unloading_clears_active_audio_tier_limits) {
    namespace j = jage::core::json;
    a::set_run_without_audio(false);
    a::Engine& e = a::engine();
    e.stop();
    const jage::test::TempDir dir_a("audio-tier-a", false), dir_b("audio-tier-b", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir_a.path(), "AudioA", error));
    JAGE_CHECK(jage::scene::Project::create(dir_b.path(), "AudioB", error));
    jage::scene::Project proj_a, proj_b;
    JAGE_CHECK(proj_a.open(dir_a.path(), error) && proj_b.open(dir_b.path(), error));
    j::Value audio_s, quality_s;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"convolution": true, "reverb_slots": 4})", audio_s, pe));
    JAGE_CHECK(j::parse(R"({"tiers": {"low": {"audio.convolution": false, "audio.reverb_slots": 2}}})", quality_s, pe));
    proj_a.settings().set("audio", audio_s);
    proj_a.settings().set("quality", quality_s);
    proj_b.settings().set("audio", audio_s);
    proj_b.settings().set("quality", quality_s);
    JAGE_CHECK(jage::scene::load_project(jage::scene::ProjectHost::Editor, proj_a).empty());
    JAGE_CHECK(a::ensure_started(error) && e.running());
    a::apply_quality_tier(proj_a.settings(), "low");
    JAGE_CHECK(jage::scene::load_project(jage::scene::ProjectHost::Editor, proj_b).empty());
    JAGE_CHECK(e.convolution() && e.impl().slot_limit == a::kMaxReverbSlots);

    a::apply_quality_tier(proj_b.settings(), "low");
    JAGE_CHECK(jage::scene::load_project(jage::scene::ProjectHost::Play, proj_a).empty());
    JAGE_CHECK(e.convolution() && e.impl().slot_limit == a::kMaxReverbSlots);

    a::apply_quality_tier(proj_a.settings(), "low");
    jage::scene::unload_project();
    JAGE_CHECK(e.convolution() && e.impl().slot_limit == a::kMaxReverbSlots);
    e.stop();
}

// A project with its own derivation cache (project.json): cold until a load derives into it.
jage::test::TempDir cold_project(const char* tag, double seconds, std::uint32_t rate) {
    jage::test::TempDir project_dir(tag, false);
    const std::string& project = project_dir.path();
    JAGE_CHECK(p::create_directories(p::join(project, "assets")));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), "{}\n"));
    const auto frames = static_cast<std::size_t>(seconds * rate);
    JAGE_CHECK(p::write_file(p::join(project, "assets/tone.wav"), jage::assets::encode_wav(pcm(rate, frames, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.05f); }))));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}}]})"));
    return project_dir;
}

JAGE_TEST(loads, a_kept_long_clip_uses_the_memory_format_by_path_and_by_id) {
    const auto dir = cold_project("resident-loop", 0.5, 48000);
    JAGE_CHECK(p::write_text(dir.child("assets.manifest.json"), R"({"version":1,"default_licence":"proprietary","entries":[
        {"id":"00000000000000a1","path":"tone.wav","licence":"proprietary","settings":{"keep_in_memory":true}}]})"));
    a::ClipPolicy policy;
    policy.stream_seconds = 0.1;
    policy.memory_format = a::ClipFormat::Pcm16;
    std::string error;
    auto path = a::load_clip_file(dir.child("assets/tone.wav"), policy, error);
    JAGE_CHECK(path != nullptr && a::wait_clip(path, error) && a::clip_info(*path).format == a::ClipFormat::Pcm16);
    auto asset = a::load_clip_asset_async(dir.path(), 0xa1, policy);
    JAGE_CHECK(asset != nullptr && a::wait_clip(asset, error) && a::clip_info(*asset).format == a::ClipFormat::Pcm16);
}

// Bug: a streamed AudioClip.Create was pending while its Opus encode ran, so SetData returned false and lost the samples.
JAGE_TEST(loads, a_clip_made_in_code_takes_its_samples_and_plays_in_the_frame_it_was_made) {
    a::Engine& e = offline();
    const JageApi& api = jage::scripting::api();
    const std::uint64_t clip = api.audio_clip_create("made", 4, 4800, 1, 48000, 1);
    JAGE_CHECK(clip != 0 && api.audio_clip_info(clip, JAGE_AUDIO_CLIP_STATE) == 0 && api.audio_clip_info(clip, JAGE_AUDIO_CLIP_CHANNELS) == 1);
    std::vector<float> data(4800), back(4800, 0.0f);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = 0.5f * std::sin(static_cast<float>(i) * 0.05f);
    JAGE_CHECK(api.audio_clip_data(clip, 1, data.data(), 0, 4800) != 0);
    JAGE_CHECK(api.audio_clip_data(clip, 0, back.data(), 0, 4800) != 0 && back[100] == data[100] && back[4799] == data[4799]);
    const float at[3] = {0, 0, 0};
    const std::uint64_t voice = api.audio_play_clip(clip, R"({"spatial": "TwoD"})", 19, at, 1, 1, 0);
    std::printf("    set %d, state %.0f, voice %llu, real %d\n", back[100] == data[100] ? 1 : 0, api.audio_clip_info(clip, JAGE_AUDIO_CLIP_STATE), static_cast<unsigned long long>(voice), e.stats().real);
    JAGE_CHECK(voice != 0 && e.stats().real == 1);
    api.audio_clip_release(clip);
}

// Bug: every load of a source run was pending, a warm cache too, and a deriving clip read 0 channels, rate and frames.
JAGE_TEST(loads, a_warm_cache_loads_at_once_and_a_deriving_clip_says_its_header_facts) {
    (void)offline();
    const jage::test::TempDir project_dir = cold_project("audio-warm", 12.0, 44100);
    const std::string& project = project_dir.path();
    const a::ClipPolicy policy;
    std::string error;
    const a::ClipRef first = a::load_clip_asset(project, 0xa1, policy, error);
    JAGE_CHECK(first != nullptr && first->pending != nullptr);
    const a::ClipInfo facts = first->info;
    a::ClipRef made = first;
    JAGE_CHECK(a::wait_clip(made, error));
    const std::uint64_t derived = a::clips_derived_at_load();
    const a::ClipRef second = a::load_clip_asset(project, 0xa1, policy, error);
    std::printf("    deriving: %u ch %u Hz %llu frames; made: %u ch %u Hz %llu frames; second load %s\n", facts.channels, facts.rate, static_cast<unsigned long long>(facts.frames), made->info.channels, made->info.rate,
                static_cast<unsigned long long>(made->info.frames), second != nullptr && second->pending == nullptr ? "at once" : "pending");
    JAGE_CHECK(facts.channels == made->info.channels && facts.rate == made->info.rate && facts.frames == made->info.frames && facts.rate == 48000);
    JAGE_CHECK(second != nullptr && second->pending == nullptr && second->info.frames == made->info.frames && a::clips_derived_at_load() == derived);
    (void)p::remove_directory(project);
}

#if !defined(_WIN32)
// Bug: a sound's load opened the project's derivation cache without the project's bound and threw everything past 4 GiB away.
JAGE_TEST(loads, a_sound_that_derives_keeps_a_project_of_five_gib_that_allows_eight) {
    const jage::test::TempDir dir("audio-cache-bound", false);
    const std::string& project = dir.path();
    p::detail::set_free_disk_bytes(std::int64_t{1} << 40);
    JAGE_CHECK(p::create_directories(p::join(project, "assets")) &&
               p::write_text(p::join(project, "project.json"), R"({"format":"jage-project","version":1,"name":"Bound","documents":[],"settings":{"cache":{"derivation_max_bytes":"8G"}},"profiles":[]})") &&
               p::write_file(p::join(project, "assets/tone.wav"), jage::assets::encode_wav(pcm(48000, 4800, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.05f); }))));
    const std::string derived = p::join(project, "cache/derived");
    std::vector<std::string> large;
    for (int n = 0; n < 5; ++n) {
        jage::assets::DerivationCache cache(derived, std::string_view{}, 0u);
        const jage::core::Sha256 key = jage::core::sha256("bound-" + std::to_string(n));
        const std::uint8_t one = 1;
        JAGE_CHECK(cache.write(key, std::span(&one, 1)));
        large.push_back(cache.path_of(key));
        JAGE_CHECK(::truncate(large.back().c_str(), off_t{1} << 30) == 0);  // 1 GiB without a block on the disk
    }
    std::string error;
    a::ClipRef clip = a::load_clip_file(p::join(project, "assets/tone.wav"), a::ClipPolicy{}, error);
    JAGE_CHECK(clip != nullptr && a::wait_clip(clip, error));
    p::detail::set_free_disk_bytes(-1);
    const auto left = std::ranges::count_if(large, [](const std::string& f) { return p::exists(f); });
    std::printf("    %d of 5 entries of 1 GiB are left after a sound was derived\n", static_cast<int>(left));
    JAGE_CHECK(left == 5);
}
#endif

JAGE_TEST(loads, the_prepared_project_reads_the_manifest_once_for_simultaneous_first_plays) {
    a::Engine& e = offline();
    const jage::test::TempDir dir = cold_project("audio-sources", 0.5, 48000);
    const std::string& project = dir.path();
    JAGE_CHECK(p::write_file(p::join(project, "assets/tune.wav"), jage::assets::encode_wav(pcm(48000, 12000, [](std::size_t) { return 0.1f; }))));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version":1,"default_licence":"proprietary","entries":[
        {"id":"00000000000000a1","path":"tone.wav","licence":"proprietary","settings":{}},
        {"id":"00000000000000a2","path":"tune.wav","licence":"proprietary","settings":{}}]})"));
    std::string error;
    for (const auto id : {0xa1u, 0xa2u}) {
        a::ClipRef clip = a::load_clip_asset(project, id, e.desc().clips, error);
        JAGE_CHECK(clip != nullptr && a::wait_clip(clip, error));
    }
    a::set_project_folder(project);
    a::prepare_clip_loads();
    jage::ecs::World world;
    a::attach_world(world, project);
    for (const auto id : {0xa1u, 0xa2u}) {
        const auto src = world.create<jage::scene::Transform, a::AudioSource>();
        auto& source = *world.get<a::AudioSource>(src);
        source.clip.id = id;
        source.spatial_blend = 0;
        source.playing = true;
    }
    jage::core::mark_frame();
    const auto frame = jage::core::current_frame();
    a::host_frame(1.0 / 60);
    int reads = 0, lists = 0;
    const auto trace = jage::core::capture();
    for (const auto& update : trace.zones) if (update.frame == frame && update.name == "audio.worlds") {
        for (const auto& z : trace.zones) {
            if (z.thread != update.thread || z.start < update.start || z.end > update.end) continue;
            if (z.name == "file.read") ++reads;
            if (z.name == "file.list") ++lists;
        }
    }
    std::printf("    two first plays: %d reads, %d directory listings, %d voices\n", reads, lists, e.stats().voices);
    JAGE_CHECK(e.stats().voices == 2 && reads == 0 && lists == 0);
    for (const auto id : {0xa1u, 0xa2u}) {
        a::ClipRef waited = a::source_clip(world, id);
        JAGE_CHECK(waited != nullptr && a::wait_clip(waited, error));
    }
    a::host_frame(1.0 / 60);
    JAGE_CHECK(e.stats().real == 2);
    a::detach_world(world);
    const auto other = cold_project("audio-sources-other", 0.125, 48000);
    a::set_project_folder(other.path());
    a::prepare_clip_loads();
    a::ClipRef clip = a::load_clip_asset(other.path(), 0xa1, e.desc().clips, error);
    JAGE_CHECK(clip != nullptr && a::wait_clip(clip, error) && clip->info.frames == 6000);
    a::set_project_folder("");
    (void)p::remove_directory(other.path());
    (void)p::remove_directory(project);
}

// A one-shot whose clip misses the lateness limit is dropped and warned once; a loop waits and starts.
JAGE_TEST(loads, a_one_shot_due_while_its_clip_derives_is_left_out_and_said_once) {
    a::Engine& e = offline();
    const jage::test::TempDir project_dir = cold_project("audio-shot", 12.0, 44100);
    const std::string& project = project_dir.path();
    struct Hold {
        bool held = true;
        Hold() { a::hold_clip_worker_for_test(true); }
        ~Hold() { release(); }
        void release() { if (held) a::hold_clip_worker_for_test(false); held = false; }
    } hold;
    std::string error;
    const a::ClipRef clip = a::load_clip_asset(project, 0xa1, a::ClipPolicy{}, error);
    JAGE_CHECK(clip != nullptr && a::clip_state(*clip) == a::ClipState::Pending);
    AudioWarnings warnings;
    a::PlaybackParams shot;
    shot.spatial = a::SpatialMode::TwoD;
    a::PlaybackParams loop = shot;
    loop.loop = true;
    const a::VoiceHandle a1 = e.play(clip, shot), a2 = e.play(clip, shot), l = e.play(clip, loop);
    for (int i = 0; i < 4; ++i) { p::sleep_ns(40'000'000); a::host_frame(0.04); }
    const bool shots_dropped = !e.active(a1) && !e.active(a2);
    const bool loop_waiting = e.active(l);
    hold.release();
    a::ClipRef made = clip;
    JAGE_CHECK(a::wait_clip(made, error));
    for (int i = 0; i < 20 && e.stats().real == 0; ++i) a::host_frame(0.02);
    std::printf("    shots dropped %d, loop waiting %d, %d warnings: %s; real voices once made %d\n", shots_dropped ? 1 : 0, loop_waiting ? 1 : 0, warnings.count, warnings.last.c_str(), e.stats().real);
    JAGE_CHECK(shots_dropped && loop_waiting && warnings.count == 1 && e.stats().real == 1);
    e.stop(l);
    (void)p::remove_directory(project);
}

// Bug: a frame took its whole length off a one-shot's wait, so a sound asked for in or after a slow frame was left out before its clip could load.
JAGE_TEST(loads, a_slow_frame_takes_no_time_from_before_the_call_off_a_one_shots_wait) {
    a::Engine& e = offline();
    const jage::test::TempDir dir = cold_project("audio-slow-frame", 1.0, 48000);
    struct Hold {
        bool held = true;
        Hold() { a::hold_clip_worker_for_test(true); }
        ~Hold() { release(); }
        void release() { if (held) a::hold_clip_worker_for_test(false); held = false; }
    } hold;
    std::string error;
    const a::ClipRef clip = a::load_clip_asset(dir.path(), 0xa1, a::ClipPolicy{}, error);
    JAGE_CHECK(clip != nullptr && a::clip_state(*clip) == a::ClipState::Pending);
    AudioWarnings warnings;
    a::PlaybackParams shot;
    shot.spatial = a::SpatialMode::TwoD;
    // a load that takes longer than the limit still loses the sound
    const a::VoiceHandle late = e.play(clip, shot);
    for (int i = 0; i < 4; ++i) { p::sleep_ns(40'000'000); a::host_frame(0.04); }
    const bool dropped = !e.active(late);
    const int said = warnings.count;
    // the frame before the call and the one that asked at its end, 0.3 s each; a machine that stood in between tries again
    a::VoiceHandle shot_voice{};
    bool after_first = false, after_second = false;
    for (int attempt = 0; attempt < 20; ++attempt) {
        shot_voice = e.play(clip, shot);
        const std::int64_t asked = a::now_ns();
        a::host_frame(0.3);
        after_first = e.active(shot_voice);
        a::host_frame(0.3);
        after_second = e.active(shot_voice);
        if (a::now_ns() - asked < 40'000'000) break;
        e.stop(shot_voice);
    }
    hold.release();
    a::ClipRef made = clip;
    JAGE_CHECK(a::wait_clip(made, error));
    a::host_frame(0.016);
    const a::VoiceState state = e.voice(shot_voice);
    a::host_frame(0.05);
    const float rms = e.buses()[0].meter.rms;
    std::printf("    a load over the limit: dropped %d, %d warnings; two frames of 0.3 s: waits %d and %d, then real %d at %.3f s, rms %.4f, %d warnings\n", dropped ? 1 : 0, said, after_first ? 1 : 0,
                after_second ? 1 : 0, e.stats().real, state.time, static_cast<double>(rms), warnings.count);
    JAGE_CHECK(dropped && said == 1);
    JAGE_CHECK(after_first && after_second && state.active && state.time < 0.1 && e.stats().real == 1 && rms > 0.01f && warnings.count == 1);
    e.stop(shot_voice);
    (void)p::remove_directory(dir.path());
}

JAGE_TEST(loads, first_play_with_held_read_never_blocks_frame_and_starts_after_release) {
    a::Engine& e = offline();
    const jage::test::TempDir dir = cold_project("audio-held-read", 0.5, 48000);
    const std::string& project = dir.path();
    a::set_project_folder(project);
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world, project);
    const auto src = world.create<jage::scene::Transform, a::AudioSource>();
    auto& source = *world.get<a::AudioSource>(src);
    source.clip.id = 0xa1;
    source.loop = false;
    source.spatial_blend = 0;
    source.playing = true;

    struct Hold {
        bool held = true;
        Hold() { a::hold_clip_worker_for_test(true); }
        ~Hold() { release(); }
        void release() { if (held) a::hold_clip_worker_for_test(false); held = false; }
    } hold;

    jage::core::reset_frame_load_waits();
    jage::core::mark_frame();
    const auto frame = jage::core::current_frame();
    {
        const jage::core::FrameThread on_frame("audio test frame");
        a::host_frame(0.016);
    }
    const auto waits = jage::core::frame_load_waits();
    int reads = 0;
    const auto trace = jage::core::capture();
    for (const auto& update : trace.zones) if (update.frame == frame && update.name == "audio.worlds") {
        for (const auto& z : trace.zones) {
            if (z.thread == update.thread && z.start >= update.start && z.end <= update.end && z.name == "file.read") ++reads;
        }
    }
    const int voices_while_held = e.stats().voices;
    const int real_while_held = e.stats().real;
    hold.release();
    a::ClipRef clip = a::source_clip(world, 0xa1);
    std::string error;
    JAGE_CHECK(clip != nullptr && a::wait_clip(clip, error));
    for (int i = 0; i < 6 && e.stats().real == 0; ++i) a::host_frame(0.016);
    a::host_frame(0.05);
    const float rms = e.buses()[0].meter.rms;
    std::printf("    held first play: reads=%d waits=%llu voices_held=%d real_held=%d real_after=%d rms=%.4f\n",
                reads, static_cast<unsigned long long>(waits.count), voices_while_held, real_while_held, e.stats().real, static_cast<double>(rms));
    JAGE_CHECK(reads == 0 && waits.count == 0 && voices_while_held == 1 && real_while_held == 0 && e.stats().real == 1 && rms > 0.01f);
    a::detach_world(world);
    a::set_project_folder("");
    (void)p::remove_directory(project);
}

JAGE_TEST(loads, late_one_shot_is_dropped_while_loop_waits_and_starts) {
    a::Engine& e = offline();
    const jage::test::TempDir dir = cold_project("audio-late-vs-loop", 0.5, 48000);
    const std::string& project = dir.path();
    a::set_project_folder(project);
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world, project);
    const auto shot_ent = world.create<jage::scene::Transform, a::AudioSource>();
    auto& shot = *world.get<a::AudioSource>(shot_ent);
    shot.clip.id = 0xa1;
    shot.loop = false;
    shot.spatial_blend = 0;
    shot.playing = true;
    const auto loop_ent = world.create<jage::scene::Transform, a::AudioSource>();
    auto& loop = *world.get<a::AudioSource>(loop_ent);
    loop.clip.id = 0xa1;
    loop.loop = true;
    loop.spatial_blend = 0;
    loop.playing = true;

    struct Hold {
        bool held = true;
        Hold() { a::hold_clip_worker_for_test(true); }
        ~Hold() { release(); }
        void release() { if (held) a::hold_clip_worker_for_test(false); held = false; }
    } hold;

    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread on_frame("audio test frame");
        for (int i = 0; i < 4; ++i) { p::sleep_ns(40'000'000); a::host_frame(0.04); }
    }
    const auto waits = jage::core::frame_load_waits();
    const bool shot_alive_late = e.active(a::source_voice(world, shot_ent.id()));
    const bool loop_alive_late = e.active(a::source_voice(world, loop_ent.id()));
    hold.release();
    a::ClipRef clip = a::source_clip(world, 0xa1);
    std::string error;
    JAGE_CHECK(clip != nullptr && a::wait_clip(clip, error));
    for (int i = 0; i < 6 && e.stats().real == 0; ++i) a::host_frame(0.016);
    a::host_frame(0.05);
    const float rms = e.buses()[0].meter.rms;
    std::printf("    late shot=%d loop=%d waits=%llu real_after=%d voices_after=%d rms=%.4f\n",
                shot_alive_late ? 1 : 0, loop_alive_late ? 1 : 0, static_cast<unsigned long long>(waits.count), e.stats().real, e.stats().voices, static_cast<double>(rms));
    JAGE_CHECK(waits.count == 0 && !shot_alive_late && loop_alive_late && e.stats().voices == 1 && e.stats().real == 1 && rms > 0.01f);
    a::detach_world(world);
    a::set_project_folder("");
    (void)p::remove_directory(project);
}

JAGE_TEST(loads, sound_group_music_prewarm_and_load_wait_accounting) {
    a::Engine& e = offline();
    const jage::test::TempDir dir = cold_project("audio-group-music-prewarm", 0.5, 48000);
    const std::string& project = dir.path();
    JAGE_CHECK(p::write_text(p::join(project, "assets/click.soundgroup.json"),
        R"({"format":"jage-sound-group","version":1,"id":"ui-click","bus":"master","loop":false,"spatial":"TwoD","variations":[{"clip":"00000000000000a1","weight":1}]})"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/theme.music.json"),
        R"({"format":"jage-music-track","version":1,"id":"theme","bus":"master","tempo":[{"bar":1,"bpm":120}],"stems":[{"id":"main","clip":"00000000000000a1"}]})"));
    JAGE_CHECK(p::write_file(p::join(project, "assets/long.wav"),
        jage::assets::encode_wav(pcm(48000, 48000 * 20, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.04f); }))));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version":1,"default_licence":"proprietary","entries":[
        {"id":"00000000000000a1","path":"tone.wav","licence":"proprietary","settings":{}},
        {"id":"00000000000000b1","path":"click.soundgroup.json","licence":"proprietary","settings":{}},
        {"id":"00000000000000c1","path":"theme.music.json","licence":"proprietary","settings":{}},
        {"id":"00000000000000d1","path":"long.wav","licence":"proprietary","settings":{}}]})"));

    // 1. Prewarmed scene document plays on its first frame with zero frame reads and zero load waits.
    a::set_project_folder(project);
    jage::scene::Document scene_doc;
    jage::scene::Entity& ent = scene_doc.create("HeroAudio", {});
    jage::core::json::Object src_obj;
    src_obj.emplace_back("clip", jage::core::json::Value("00000000000000a1"));
    src_obj.emplace_back("group", jage::core::json::Value("00000000000000b1"));
    ent.components["AudioSource"] = jage::core::json::Value(std::move(src_obj));
    a::prewarm_document(project, scene_doc);
    struct PrewarmFence {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
    } fence;
    a::post_clip_job([&] {
        {
            const std::lock_guard lock(fence.mutex);
            fence.done = true;
        }
        fence.cv.notify_all();
    });
    {
        std::unique_lock lock(fence.mutex);
        fence.cv.wait(lock, [&] { return fence.done; });
    }
    JAGE_CHECK(fence.done);

    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    a::attach_world(world, project);
    const auto pre_src = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(pre_src)->group.id = 0xb1;
    world.get<a::AudioSource>(pre_src)->playing = true;
    jage::core::reset_frame_load_waits();
    jage::core::mark_frame();
    const auto f0 = jage::core::current_frame();
    {
        const jage::core::FrameThread on_frame("audio prewarm frame");
        a::host_frame(0.016);
    }
    int pre_reads = 0;
    const auto pre_trace = jage::core::capture();
    for (const auto& update : pre_trace.zones) if (update.frame == f0 && update.name == "audio.worlds") {
        for (const auto& z : pre_trace.zones)
            if (z.thread == update.thread && z.start >= update.start && z.end <= update.end && z.name == "file.read") ++pre_reads;
    }
    JAGE_CHECK(pre_reads == 0 && jage::core::frame_load_waits().count == 0 && e.stats().real == 1);

    // 2. Cold 20 s WAV first play on AudioSource never blocks the frame and records 0 load waits.
    const auto long_src = world.create<jage::scene::Transform, a::AudioSource>();
    world.get<a::AudioSource>(long_src)->clip.id = 0xd1;
    world.get<a::AudioSource>(long_src)->loop = true;
    world.get<a::AudioSource>(long_src)->spatial_blend = 0;
    world.get<a::AudioSource>(long_src)->playing = true;
    jage::core::reset_frame_load_waits();
    const std::int64_t t0 = a::now_ns();
    {
        const jage::core::FrameThread on_frame("audio long wav frame");
        a::host_frame(0.016);
    }
    const double long_first_frame_ms = static_cast<double>(a::now_ns() - t0) / 1e6;
    const auto long_waits = jage::core::frame_load_waits();
    std::printf("    prewarmed first-frame reads=%d; cold 20 s WAV first play frame=%.3f ms, load_waits=%llu\n",
                pre_reads, long_first_frame_ms, static_cast<unsigned long long>(long_waits.count));
    JAGE_CHECK(long_waits.count == 0);

    // 3. Explicit wait_clip on a FrameThread records a LoadWait naming the clip.
    a::ClipRef waited = a::source_clip(world, 0xd1);
    std::string error;
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread on_frame("audio explicit wait");
        if (waited != nullptr && a::clip_state(*waited) == a::ClipState::Pending) {
            JAGE_CHECK(a::wait_clip(waited, error));
        } else {
            // If the worker finished already, exercise synchronous load_clip_asset on a frame thread.
            a::ClipRef sync_clip = a::load_clip_asset(project, 0xd1, e.desc().clips, error);
            JAGE_CHECK(sync_clip != nullptr);
            if (a::clip_state(*sync_clip) == a::ClipState::Pending) JAGE_CHECK(a::wait_clip(sync_clip, error));
        }
    }
    const auto recorded = jage::core::frame_load_waits();
    std::printf("    explicit frame wait: count=%llu longest='%s'\n", static_cast<unsigned long long>(recorded.count), recorded.longest.c_str());
    JAGE_CHECK(recorded.count >= 1 && (recorded.longest.find("long.wav") != std::string::npos || recorded.longest.find("00000000000000d1") != std::string::npos));

    // 4. Music track_from_json loads stems off-frame with 0 LoadWaits.
    std::string music_text;
    jage::core::json::Value music_doc;
    jage::core::json::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(project, "assets/theme.music.json"), music_text) && jage::core::json::parse(music_text, music_doc, pe));
    a::MusicTrackDesc track;
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread on_frame("audio music frame");
        JAGE_CHECK(a::track_from_json(music_doc, project, e.desc().clips, track, error));
    }
    JAGE_CHECK(jage::core::frame_load_waits().count == 0 && track.stems.size() == 1 && track.stems[0].clip != nullptr);
    a::detach_world(world);
    a::set_project_folder("");
    (void)p::remove_directory(project);
}

// Bug: a clip worker that did not start derived on the caller without a word.
JAGE_TEST(loads, a_clip_worker_that_does_not_start_is_said_once_and_its_clips_derive_on_the_caller) {
    (void)offline();
    const jage::test::TempDir project_dir = cold_project("audio-no-worker", 1.0, 48000);
    const std::string& project = project_dir.path();
    AudioWarnings warnings;
    a::restart_clip_worker_for_test(true);
    std::string error;
    const a::ClipRef first = a::load_clip_asset(project, 0xa1, a::ClipPolicy{}, error);
    JAGE_CHECK(p::remove_directory(p::join(project, "cache")));
    const a::ClipRef second = a::load_clip_asset(project, 0xa1, a::ClipPolicy{}, error);
    a::restart_clip_worker_for_test(false);
    std::printf("    %d warnings: %s; encoder on the caller %d\n", warnings.count, warnings.last.c_str(), a::clip_encoder_thread() == p::current_thread_id() ? 1 : 0);
    JAGE_CHECK(first != nullptr && a::clip_state(*first) == a::ClipState::Ready && second != nullptr && a::clip_state(*second) == a::ClipState::Ready);
    JAGE_CHECK(warnings.count == 1 && warnings.last.find("did not start") != std::string::npos && a::clip_encoder_thread() == p::current_thread_id());
    (void)p::remove_directory(project);
}

JAGE_TEST(loads, a_script_load_without_a_device_defers_the_project_policy_and_read) {
    a::engine().stop();
    const auto project = cold_project("clip-no-device", 1.0, 48000);
    a::set_project_folder(project.path());
    const auto& api = jage::scripting::api();
    a::hold_clip_worker_for_test(true);
    jage::core::reset_frame_load_waits();
    std::uint64_t handle = 0;
    {
        const jage::core::FrameThread frame("script clip without a device");
        handle = api.audio_clip_load(0xa1);
        JAGE_CHECK(handle != 0 && api.audio_clip_info(handle, JAGE_AUDIO_CLIP_FRAMES) == 0);
    }
    a::hold_clip_worker_for_test(false);
    a::ClipRef clip = a::clip_handle(handle);
    std::string error;
    JAGE_CHECK(a::wait_clip(clip, error) && api.audio_clip_info(handle, JAGE_AUDIO_CLIP_FRAMES) == 48000);
    JAGE_CHECK(!a::engine().running() && jage::core::frame_load_waits().count == 0);
    api.audio_clip_release(handle);
    clip.reset();
    a::hold_clip_worker_for_test(true);
    {
        const jage::core::FrameThread frame("known clip without a device");
        handle = api.audio_clip_load(0xa1);
        JAGE_CHECK(api.audio_clip_info(handle, JAGE_AUDIO_CLIP_STATE) == 1 && api.audio_clip_info(handle, JAGE_AUDIO_CLIP_FRAMES) == 48000);
    }
    a::hold_clip_worker_for_test(false);
    clip = a::clip_handle(handle);
    JAGE_CHECK(a::wait_clip(clip, error));
    api.audio_clip_release(handle);
    a::set_project_folder({});
}

JAGE_TEST(loads, a_missing_clip_worker_fails_the_request_without_reading_in_the_frame) {
    const auto project = cold_project("clip-worker-off", 1.0, 48000);
    a::restart_clip_worker_for_test(true);
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread frame("no clip worker");
        const a::ClipRef clip = a::load_clip_asset_async(project.path(), 0xa1, {});
        JAGE_CHECK(clip && a::clip_state(*clip) == a::ClipState::Failed);
    }
    a::restart_clip_worker_for_test(false);
    JAGE_CHECK(jage::core::frame_load_waits().count == 0);
}

// GetData and SetData on a clip still deriving answer false at once, said once per clip, and never hold the caller for the derive; a streamed clip refuses SetData.
JAGE_TEST(loads, data_calls_on_a_deriving_clip_answer_false_at_once_and_a_streamed_clip_refuses_set_data) {
    (void)offline();
    const jage::test::TempDir project_dir = cold_project("audio-data-deriving", 12.0, 44100);
    const std::string& project = project_dir.path();
    const JageApi& api = jage::scripting::api();
    jage::audio::set_project(project);
    AudioWarnings warnings;
    const std::uint64_t clip = api.audio_clip_load(0xa1);
    std::vector<float> buffer(4800, 0.25f);
    const bool read = api.audio_clip_data(clip, 0, buffer.data(), 0, 4800) != 0, wrote = api.audio_clip_data(clip, 1, buffer.data(), 0, 4800) != 0;
    const int said_deriving = warnings.count;
    const double state = api.audio_clip_info(clip, JAGE_AUDIO_CLIP_STATE), frames = api.audio_clip_info(clip, JAGE_AUDIO_CLIP_FRAMES);
    a::ClipRef deriving = a::clip_handle(clip);
    std::string error;
    JAGE_CHECK(a::wait_clip(deriving, error));
    const bool read_made = api.audio_clip_data(clip, 0, buffer.data(), 0, 4800) != 0, wrote_streamed = api.audio_clip_data(clip, 1, buffer.data(), 0, 4800) != 0;
    std::printf("    deriving: get %d set %d, state after both %.0f, %.0f frames, %d warnings; made: get %d, set on the stream %d, %d warnings: %s\n", read ? 1 : 0, wrote ? 1 : 0, state, frames, said_deriving,
                read_made ? 1 : 0, wrote_streamed ? 1 : 0, warnings.count, warnings.last.c_str());
    // still deriving after both calls: neither waited for the derive
    JAGE_CHECK(!read && !wrote && state == 1 && frames == 576000 && said_deriving == 1);
    JAGE_CHECK(read_made && !wrote_streamed && warnings.count == 2 && warnings.last.find("read-only") != std::string::npos);
    api.audio_clip_release(clip);
    jage::audio::set_project("");
    (void)p::remove_directory(project);
}

// Bug: on a fixed clock AudioClip.Load ended on the loader's wall-clock time, so the frame a clip was ready in moved with the machine's load.
JAGE_TEST(loads, a_fixed_clock_load_is_ready_in_its_frame_whatever_the_loader_delay) {
    (void)offline();
    const JageApi& api = jage::scripting::api();
    // the first of ten frames in which the clip is no longer pending, -1 for none
    const auto ready_frame = [&](const char* tag, bool fixed, std::int64_t delay_ns) {
        const jage::test::TempDir project_dir = cold_project(tag, 0.5, 48000);
        jage::audio::set_project(project_dir.path());
        jage::scripting::set_fixed_clock(fixed);
        a::delay_clip_worker_for_test(delay_ns);
        const std::uint64_t clip = api.audio_clip_load(0xa1);
        int frame = -1;
        for (int i = 0; i < 10 && frame < 0; ++i) {
            if (api.audio_clip_info(clip, JAGE_AUDIO_CLIP_STATE) != 1) frame = i;
            a::host_frame(1.0 / 60);
        }
        a::delay_clip_worker_for_test(0);
        jage::scripting::set_fixed_clock(false);
        a::ClipRef made = a::clip_handle(clip);
        std::string error;
        const bool loaded = a::wait_clip(made, error);
        api.audio_clip_release(clip);
        jage::audio::set_project("");
        (void)p::remove_directory(project_dir.path());
        return loaded ? frame : -2;
    };
    const int fixed_fast = ready_frame("audio-fixed-fast", true, 0), fixed_slow = ready_frame("audio-fixed-slow", true, 300'000'000);
    const int real_slow = ready_frame("audio-real-slow", false, 300'000'000);
    std::printf("    ready frame on a fixed clock: %d without a loader delay, %d with 300 ms; real time with 300 ms: %d\n", fixed_fast, fixed_slow, real_slow);
    JAGE_CHECK(fixed_fast == 0 && fixed_slow == 0);
    // a real-time run still loads off the frame: pending in the frame that asked
    JAGE_CHECK(real_slow != 0 && real_slow != -2);
}

// Bug: the manifest cache keyed on size and time served the old manifest after a rewrite of the same size within the time's resolution.
JAGE_TEST(loads, a_manifest_rewritten_with_the_same_size_is_read_again) {
    (void)offline();
    const jage::test::TempDir project_dir = cold_project("audio-manifest", 0.5, 48000);
    const std::string& project = project_dir.path();
    JAGE_CHECK(p::write_file(p::join(project, "assets/tune.wav"), jage::assets::encode_wav(pcm(48000, 96000, [](std::size_t i) { return 0.2f * std::sin(static_cast<float>(i) * 0.03f); }))));
    std::string error;
    a::ClipRef first = a::load_clip_asset(project, 0xa1, a::ClipPolicy{}, error);
    JAGE_CHECK(first != nullptr && a::wait_clip(first, error));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tune.wav", "licence": "proprietary", "settings": {}}]})"));
    a::ClipRef second = a::load_clip_asset(project, 0xa1, a::ClipPolicy{}, error);
    JAGE_CHECK(second != nullptr && a::wait_clip(second, error));
    std::printf("    before %.2f s, after the same-size rewrite %.2f s\n", first->info.seconds(), second->info.seconds());
    JAGE_CHECK(first->info.seconds() < 0.6 && second->info.seconds() > 1.9);
    (void)p::remove_directory(project);
}

namespace {
std::string audio_fixture_path(std::string_view name) {
    std::string env;
    if (p::get_env("JAGE_ASSETS_FIXTURES", env) && !env.empty()) {
        const std::string candidate = p::join(p::join(env, "audio"), name);
        if (p::exists(candidate)) return candidate;
    }
    for (std::string dir = p::executable_directory(); !dir.empty() && dir != p::parent_path(dir); dir = std::string(p::parent_path(dir))) {
        const std::string candidate = p::join(p::join(dir, "engine/assets/tests/fixtures/audio"), name);
        if (p::exists(candidate)) return candidate;
    }
    return {};
}
}  // namespace

// The tone is a loop of whole periods: an MP3 of it that kept the encoder's silence would fall silent at every pass.
JAGE_TEST(loads, an_mp3_loops_through_its_seam_as_its_source_does) {
    const jage::test::TempDir project("audio-mp3-loop");
    JAGE_CHECK(p::write_text(project.child("project.json"), "{}"));
    const auto looped = [&](std::string_view name) {
        a::Engine& e = offline();
        std::vector<std::uint8_t> bytes;
        std::string error;
        a::ClipPolicy policy;
        policy.memory_format = a::ClipFormat::Pcm16;
        const std::string file = project.child(std::string(name)), wav = project.child("capture.wav");
        JAGE_CHECK(p::read_file(audio_fixture_path(name), bytes) && p::write_file(file, bytes));
        a::ClipRef clip = a::load_clip_file(file, policy, error);
        JAGE_CHECK(clip != nullptr && a::wait_clip(clip, error) && a::clip_info(*clip).frames == 11025 && a::clip_info(*clip).rate == 44100);
        JAGE_CHECK(e.start_capture(wav, error));
        a::PlaybackParams params;
        params.spatial = a::SpatialMode::TwoD;
        params.loop = true;
        (void)e.play(clip, params);
        for (int i = 0; i < 8; ++i) e.frame(0.1);  // three passes of 0.25 s and the seams between them
        e.stop_capture();
        e.stop_all();
        e.frame(0.1);  // this voice's stop fade is not in the next capture
        jage::assets::AudioClip out;
        JAGE_CHECK(read_capture(wav, out));
        return out;
    };
    const jage::assets::AudioClip source = looped("tone16.wav"), mp3 = looped("tone.mp3");
    JAGE_CHECK(source.channels == mp3.channels && source.frames() >= 36000 && source.samples.size() == mp3.samples.size());
    float worst = 0, level = 0;
    for (std::size_t i = 0; i < std::min(source.samples.size(), mp3.samples.size()); ++i) {
        worst = std::max(worst, std::fabs(source.samples[i] - mp3.samples[i]));
        level = std::max(level, std::fabs(source.samples[i]));
    }
    std::printf("    a looped MP3 is at most %.4f from its looped source, whose level is %.4f\n", static_cast<double>(worst), static_cast<double>(level));
    JAGE_CHECK(level > 0.3f && worst < 0.03f);
}

JAGE_TEST(loads, runtime_clip_file_loads_short_wav_and_ogg_downmixes_multichannel_and_reports_errors) {
    a::Engine& e = offline();
    const jage::test::TempDir tmp("audio-runtime-file");
    const std::string wav_path = tmp.child("short.wav");
    JAGE_CHECK(p::write_file(wav_path, jage::assets::encode_wav(pcm(44100, 8820, [](std::size_t i) {
        return 0.4f * std::sin(static_cast<float>(i) * 2.0f * 3.14159265f * 440.0f / 44100.0f);
    }))));
    // 4-channel WAV: downmixed to stereo for both short in-memory and streamed runtime clips
    jage::assets::AudioClip quad;
    quad.sample_rate = 48000;
    quad.channels = 4;
    quad.samples.resize(4800u * 4u);
    for (std::size_t f = 0; f < 4800; ++f) {
        quad.samples[f * 4 + 0] = 0.6f;
        quad.samples[f * 4 + 1] = 0.2f;
        quad.samples[f * 4 + 2] = 0.2f;
        quad.samples[f * 4 + 3] = 0.6f;
    }
    const std::string quad_path = tmp.child("quad.wav");
    JAGE_CHECK(p::write_file(quad_path, jage::assets::encode_wav(quad, 32)));
    const std::string ogg_src = audio_fixture_path("tone.ogg");
    const std::string flac_src = audio_fixture_path("tone.flac");
    JAGE_CHECK(!ogg_src.empty() && !flac_src.empty());

    a::ClipPolicy policy;
    policy.stream_seconds = 1.0;
    std::string error;
    const a::ClipRef wav_clip = a::load_runtime_clip_file(wav_path, policy, error);
    JAGE_CHECK(wav_clip != nullptr && error.empty());
    JAGE_CHECK(a::clip_state(*wav_clip) == a::ClipState::Ready && !wav_clip->info.streamed());
    JAGE_CHECK(wav_clip->info.format == a::ClipFormat::Pcm16 && wav_clip->info.rate == 44100 && wav_clip->info.channels == 1 && wav_clip->info.frames == 8820);

    const a::ClipRef quad_clip = a::load_runtime_clip_file(quad_path, policy, error);
    JAGE_CHECK(quad_clip != nullptr && quad_clip->info.channels == 2 && quad_clip->info.frames == 4800);
    float quad_win[8]{};
    JAGE_CHECK(a::clip_read_samples(*quad_clip, 10, 4, quad_win, error));
    for (int i = 0; i < 8; ++i) JAGE_CHECK(std::fabs(quad_win[i] - 0.4f) < 1e-3f);

    const a::ClipRef ogg_clip = a::load_runtime_clip_file(ogg_src, policy, error);
    JAGE_CHECK(ogg_clip != nullptr && error.empty());
    JAGE_CHECK(a::clip_state(*ogg_clip) == a::ClipState::Ready && !ogg_clip->info.streamed());
    JAGE_CHECK(ogg_clip->info.format == a::ClipFormat::Pcm16 && ogg_clip->info.rate == 44100 && ogg_clip->info.channels == 2 && ogg_clip->info.frames > 10000);

    // Both short runtime clips play cleanly through the offline mixer
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    float wav_rms = 0.0f, ogg_rms = 0.0f;
    JAGE_CHECK(e.play(wav_clip, params).valid());
    for (int i = 0; i < 6; ++i) { e.frame(0.02); wav_rms = std::max(wav_rms, e.buses()[0].meter.rms); }
    e.stop_all();
    for (int i = 0; i < 4; ++i) e.frame(0.02);
    JAGE_CHECK(e.play(ogg_clip, params).valid());
    for (int i = 0; i < 6; ++i) { e.frame(0.02); ogg_rms = std::max(ogg_rms, e.buses()[0].meter.rms); }
    JAGE_CHECK(wav_rms > 0.05f && ogg_rms > 0.05f);

    // Error cases: empty path, missing, directory, 0-byte, 0-frame WAV, corrupt WAV, corrupt Ogg, FLAC, out-of-range rate/channels
    JAGE_CHECK(a::load_runtime_clip_file("", policy, error) == nullptr && !error.empty());
    JAGE_CHECK(a::load_runtime_clip_file(tmp.child("missing.ogg"), policy, error) == nullptr && !error.empty());
    JAGE_CHECK(a::load_runtime_clip_file(tmp.path(), policy, error) == nullptr && !error.empty());

    const std::string zero_path = tmp.child("empty.wav");
    JAGE_CHECK(p::write_file(zero_path, {}));
    JAGE_CHECK(a::load_runtime_clip_file(zero_path, policy, error) == nullptr && error.find("empty") != std::string::npos);

    const std::string zero_frames = tmp.child("zero_frames.wav");
    JAGE_CHECK(p::write_file(zero_frames, jage::assets::encode_wav(pcm(48000, 0, [](std::size_t) { return 0.0f; }))));
    JAGE_CHECK(a::load_runtime_clip_file(zero_frames, policy, error) == nullptr && !error.empty());

    const std::string bad_wav = tmp.child("bad.wav");
    const std::uint8_t bad_wav_bytes[16] = {'R', 'I', 'F', 'F', 8, 0, 0, 0, 'W', 'A', 'V', 'E', 'b', 'a', 'd', '!'};
    JAGE_CHECK(p::write_file(bad_wav, bad_wav_bytes));
    JAGE_CHECK(a::load_runtime_clip_file(bad_wav, policy, error) == nullptr && !error.empty());

    const std::string bad_ogg = tmp.child("bad.ogg");
    const std::uint8_t bad_ogg_bytes[16] = {'O', 'g', 'g', 'S', 0, 2, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    JAGE_CHECK(p::write_file(bad_ogg, bad_ogg_bytes));
    JAGE_CHECK(a::load_runtime_clip_file(bad_ogg, policy, error) == nullptr && !error.empty());

    JAGE_CHECK(a::load_runtime_clip_file(flac_src, policy, error) == nullptr && error.find("unsupported") != std::string::npos);

    const std::string low_rate = tmp.child("low_rate.wav");
    JAGE_CHECK(p::write_file(low_rate, jage::assets::encode_wav(pcm(500, 64, [](std::size_t) { return 0.1f; }))));
    JAGE_CHECK(a::load_runtime_clip_file(low_rate, policy, error) == nullptr && error.find("rate") != std::string::npos);

    std::vector<std::uint8_t> many_ch = jage::assets::encode_wav(pcm(48000, 64, [](std::size_t) { return 0.1f; }));
    many_ch[22] = 20;
    many_ch[23] = 0;
    const std::string many_ch_path = tmp.child("many_ch.wav");
    JAGE_CHECK(p::write_file(many_ch_path, many_ch));
    JAGE_CHECK(a::load_runtime_clip_file(many_ch_path, policy, error) == nullptr && error.find("channel") != std::string::npos);
}

JAGE_TEST(streaming, runtime_vorbis_and_wav_streams_play_seek_loop_concurrently_and_survive_release) {
    a::Engine& e = offline();
    const jage::test::TempDir tmp("audio-runtime-stream");
    const std::string wav_path = tmp.child("long.wav");
    JAGE_CHECK(p::write_file(wav_path, jage::assets::encode_wav(pcm(44100, 44100, [](std::size_t i) {
        return 0.35f * std::sin(static_cast<float>(i) * 2.0f * 3.14159265f * 330.0f / 44100.0f);
    }))));
    const std::string ogg_src = audio_fixture_path("tone.ogg");
    JAGE_CHECK(!ogg_src.empty());

    a::ClipPolicy policy;
    policy.stream_seconds = 0.05;
    std::string error;
    a::ClipRef wav_clip = a::load_runtime_clip_file(wav_path, policy, error);
    JAGE_CHECK(wav_clip != nullptr && wav_clip->info.format == a::ClipFormat::WavStream && wav_clip->info.streamed());
    a::ClipRef ogg_clip = a::load_runtime_clip_file(ogg_src, policy, error);
    JAGE_CHECK(ogg_clip != nullptr && ogg_clip->info.format == a::ClipFormat::VorbisStream && ogg_clip->info.streamed());

    // Windowed read matches full clip samples on both streamed formats
    jage::assets::AudioClip full_ogg, full_wav;
    JAGE_CHECK(a::clip_samples(*ogg_clip, full_ogg, error) && a::clip_samples(*wav_clip, full_wav, error));
    std::vector<float> win(512u * 2u, 0.0f);
    JAGE_CHECK(a::clip_read_samples(*ogg_clip, 2000, 512, win.data(), error));
    float win_peak = 0.0f;
    for (std::size_t i = 0; i < win.size(); ++i) {
        win_peak = std::max(win_peak, std::fabs(win[i]));
        JAGE_CHECK(std::fabs(win[i] - full_ogg.samples[2000u * 2u + i]) < 1e-4f);
    }
    JAGE_CHECK(win_peak > 0.2f);
    std::vector<float> wav_win(512, 0.0f);
    JAGE_CHECK(a::clip_read_samples(*wav_clip, 4000, 512, wav_win.data(), error));
    float wav_win_peak = 0.0f;
    for (std::size_t i = 0; i < wav_win.size(); ++i) {
        wav_win_peak = std::max(wav_win_peak, std::fabs(wav_win[i]));
        JAGE_CHECK(std::fabs(wav_win[i] - full_wav.samples[4000u + i]) < 1e-6f);
    }
    JAGE_CHECK(wav_win_peak > 0.2f);

    // Streamed 4-channel float WAV with extreme finite values (+-3e38f): downmixes to stereo and never poisons the mixer with NaN
    jage::assets::AudioClip extreme_quad;
    extreme_quad.sample_rate = 44100;
    extreme_quad.channels = 4;
    extreme_quad.samples.resize(8820u * 4u, 0.25f);
    for (std::size_t f = 0; f < 64; ++f) {
        extreme_quad.samples[f * 4 + 0] = (f % 2 == 0) ? 3.0e38f : -3.0e38f;
        extreme_quad.samples[f * 4 + 1] = (f % 2 == 0) ? -3.0e38f : 3.0e38f;
        extreme_quad.samples[f * 4 + 2] = 0.4f;
        extreme_quad.samples[f * 4 + 3] = 0.4f;
    }
    const std::string extreme_path = tmp.child("extreme_quad.wav");
    JAGE_CHECK(p::write_file(extreme_path, jage::assets::encode_wav(extreme_quad, 32)));
    const a::ClipRef extreme_clip = a::load_runtime_clip_file(extreme_path, policy, error);
    JAGE_CHECK(extreme_clip != nullptr && extreme_clip->info.format == a::ClipFormat::WavStream && extreme_clip->info.channels == 2);
    float ex_win[8]{};
    JAGE_CHECK(a::clip_read_samples(*extreme_clip, 0, 4, ex_win, error));
    for (float s : ex_win) JAGE_CHECK(std::isfinite(s) && std::fabs(s - 0.2f) < 1e-5f);
    a::PlaybackParams ex_params;
    ex_params.spatial = a::SpatialMode::TwoD;
    JAGE_CHECK(e.play(extreme_clip, ex_params).valid());
    for (int i = 0; i < 6; ++i) {
        e.frame(0.02);
        JAGE_CHECK(std::isfinite(e.buses()[0].meter.rms) && std::isfinite(e.buses()[0].meter.peak));
    }
    e.stop_all();
    for (int i = 0; i < 4; ++i) e.frame(0.02);

    // Concurrent voices of the same streamed Ogg clip keep independent decoder state, loop, and seek cleanly
    a::PlaybackParams loop_params;
    loop_params.spatial = a::SpatialMode::TwoD;
    loop_params.loop = true;
    const a::VoiceHandle v1 = e.play(ogg_clip, loop_params);
    const a::VoiceHandle v2 = e.play(ogg_clip, loop_params);
    JAGE_CHECK(v1.valid() && v2.valid());
    e.seek(v2, 0.12);
    wait_for_streams(e);
    float ogg_rms = 0.0f;
    for (int i = 0; i < 20; ++i) {
        e.frame(0.02);
        ogg_rms = std::max(ogg_rms, e.buses()[0].meter.rms);
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(ogg_rms > 0.05f && e.active(v1) && e.active(v2));
    e.stop_all();
    for (int i = 0; i < 4; ++i) e.frame(0.02);

    // Streamed WAV plays to completion, and releasing the caller ClipRef keeps it alive until reset
    a::PlaybackParams shot;
    shot.spatial = a::SpatialMode::TwoD;
    const std::weak_ptr<const a::Clip> weak_wav = wav_clip;
    const a::VoiceHandle vw = e.play(wav_clip, shot);
    wav_clip.reset();
    JAGE_CHECK(vw.valid() && !weak_wav.expired());
    wait_for_streams(e);
    float wav_rms = 0.0f;
    for (int i = 0; i < 10; ++i) {
        e.frame(0.04);
        wav_rms = std::max(wav_rms, e.buses()[0].meter.rms);
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(wav_rms > 0.05f);
    e.reset();
    for (int i = 0; i < 4; ++i) e.frame(0.02);
    const jage::test::HangDeadline wait;
    while (!weak_wav.expired() && wait.open()) p::sleep_ns(2'000'000);
    JAGE_CHECK(weak_wav.expired());
}

JAGE_TEST(loads, a_clip_listed_below_a_link_out_of_the_project_does_not_load) {
    (void)offline();
    jage::test::TempDir dir("audio-link-out", false);
    const std::string project = p::join(dir.path(), "project"), outside = p::join(dir.path(), "outside");
    JAGE_CHECK(p::create_directories(p::join(project, "assets")) && p::create_directories(outside));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), "{}\n"));
    JAGE_CHECK(p::write_file(p::join(outside, "tone.wav"), jage::assets::encode_wav(pcm(48000, 4800, [](std::size_t i) { return 0.3f * std::sin(static_cast<float>(i) * 0.05f); }))));
    JAGE_CHECK(p::create_directory_link(outside, p::join(project, "assets/sfx")));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000b1", "path": "sfx/tone.wav", "licence": "proprietary", "settings": {}}]})"));
    std::string error;
    JAGE_CHECK(a::load_clip_asset(project, 0xb1, a::ClipPolicy{}, error) == nullptr && !error.empty());
}

namespace {
// A built game's files by path, folders from their names: the mount a pack that opens adds parts to.
struct GrowingTree final : p::MountedTree {
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    mutable std::atomic<int> frame_accesses{0};
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override {
        if (jage::core::on_frame_thread()) ++frame_accesses;
        const auto it = files.find(r);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool stat(std::string_view r, p::FileInfo& out) const override {
        if (jage::core::on_frame_thread()) ++frame_accesses;
        out = p::FileInfo{};
        out.name = std::string(p::file_name(r));
        if (const auto it = files.find(r); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        for (const auto& f : files) if (f.first.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view r, std::vector<p::FileInfo>& out) const override {
        if (jage::core::on_frame_thread()) ++frame_accesses;
        out.clear();
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        for (const auto& f : files) {
            if (!f.first.starts_with(prefix)) continue;
            const std::string rest = f.first.substr(prefix.size());
            const std::size_t slash = rest.find('/');
            p::FileInfo fi;
            fi.name = rest.substr(0, slash);
            fi.directory = slash != std::string::npos;
            if (out.empty() || out.back().name != fi.name) out.push_back(std::move(fi));
        }
        return true;
    }
    void put(std::string_view path, std::string_view text) { files[std::string(path)] = std::vector<std::uint8_t>(text.begin(), text.end()); }
};
}  // namespace

JAGE_TEST(loads, pending_clips_report_the_playback_dimensions_from_the_build) {
    (void)offline();
    const jage::test::TempDir dir("clip-playback");
    const std::string root = dir.child("built");
    auto tree = std::make_shared<GrowingTree>();
    tree->put("project.json", "{}");
    tree->put("assets.manifest.json", R"({"version":1,"entries":[
        {"id":"00000000000000a1","path":"tone.wav","licence":"proprietary","settings":{}},
        {"id":"00000000000000a2","path":"stream.ogg","licence":"proprietary","settings":{"load_type":"streaming"}}]})");
    auto& ogg = tree->files["assets/stream.ogg"];
    std::string error;
    jage::assets::AudioHeader header;
    JAGE_CHECK(p::read_file(audio_fixture_path("tone.ogg"), ogg) && jage::assets::probe_audio(ogg, header, error));
    const auto key = jage::core::sha256("clip-table-test");
    jage::assets::AudioBlob blob;
    jage::assets::AudioTarget target;
    target.format = jage::assets::AudioFormat::Pcm16;
    JAGE_CHECK(jage::assets::encode_audio(pcm(24000, 12000, [](std::size_t) { return 0.1f; }), target, blob, error));
    tree->files["cache/derived/" + key.hex().substr(0, 2) + "/" + key.hex()] = jage::assets::serialize_audio_blob(blob);
    const std::string table = a::clip_table_json({}, {{"assets/tone.wav", key}}, {"assets/stream.ogg"},
        {{"assets/tone.wav", {24000, 1, 12000}}, {"assets/stream.ogg", header}});
    tree->put(a::kClipTablePath, table);
    p::mount(root, tree);
    a::set_project_folder(root);
    a::prepare_clip_loads();
    const auto& api = jage::scripting::api();
    const auto matches = [&](std::uint64_t handle, const jage::assets::AudioHeader& h) {
        return api.audio_clip_info(handle, JAGE_AUDIO_CLIP_FRAMES) == static_cast<double>(h.frames) &&
               api.audio_clip_info(handle, JAGE_AUDIO_CLIP_CHANNELS) == h.channels &&
               api.audio_clip_info(handle, JAGE_AUDIO_CLIP_RATE) == h.sample_rate &&
               api.audio_clip_info(handle, JAGE_AUDIO_CLIP_SECONDS) == h.seconds();
    };
    a::hold_clip_worker_for_test(true);
    std::uint64_t tone = 0, stream = 0;
    a::ClipRef file;
    {
        const jage::core::FrameThread frame("packed clips");
        tone = api.audio_clip_load(0xa1);
        stream = api.audio_clip_load(0xa2);
        file = a::load_clip_file_async(p::join(root, "assets/tone.wav"), {});
        JAGE_CHECK(file && a::clip_state(*file) == a::ClipState::Pending && a::clip_facts(*file).frames == 12000);
        JAGE_CHECK(api.audio_clip_info(tone, JAGE_AUDIO_CLIP_STATE) == 1 && api.audio_clip_info(stream, JAGE_AUDIO_CLIP_STATE) == 1);
        std::printf("    pending build: blob %.0f frames, source %.0f frames, %d frame accesses\n",
                    api.audio_clip_info(tone, JAGE_AUDIO_CLIP_FRAMES), api.audio_clip_info(stream, JAGE_AUDIO_CLIP_FRAMES), tree->frame_accesses.load());
        JAGE_CHECK(matches(tone, {24000, 1, 12000}) && matches(stream, header) && tree->frame_accesses == 0);
    }
    a::hold_clip_worker_for_test(false);
    JAGE_CHECK(a::wait_clip(file, error));
    for (const auto handle : {tone, stream}) {
        auto clip = a::clip_handle(handle);
        JAGE_CHECK(clip && a::wait_clip(clip, error));
    }
    JAGE_CHECK(matches(tone, {24000, 1, 12000}) && matches(stream, header));
    api.audio_clip_release(tone);
    api.audio_clip_release(stream);
    a::set_project_folder({});
    jage::core::json::Value old;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(table, old, pe));
    old.set("version", 2);
    old.erase("playback");
    tree->put(a::kClipTablePath, jage::core::json::write(old));
    tree->grew();
    auto legacy = a::load_clip_asset(root, 0xa1, {}, error);
    JAGE_CHECK(legacy && a::clip_state(*legacy) == a::ClipState::Ready && legacy->info.frames == 12000);
    p::unmount(root);
}

JAGE_TEST(loads, pending_clips_report_the_imported_dimensions_under_the_playback_policy) {
    const jage::jobs::ScopedStart jobs(2);
    const auto dir = cold_project("clip-import", 0.25, 44100);
    auto wave = pcm(44100, 3 * 11025, [](std::size_t) { return 0.1f; });
    wave.channels = 3;
    JAGE_CHECK(p::write_file(dir.child("assets/tone.wav"), jage::assets::encode_wav(wave)));
    {
        jage::assets::Database scan(dir.path());
        JAGE_CHECK(scan.open());
        scan.scan();
        JAGE_CHECK(scan.save_index());
    }
    jage::assets::Database db(dir.path());
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    a::set_project_folder(dir.path());
    a::bind_clip_assets(&db);
    a::ClipPolicy policy;
    policy.stream_seconds = 0.1;
    a::hold_clip_worker_for_test(true);
    a::ClipRef clip;
    {
        const jage::core::FrameThread frame("imported clip");
        clip = a::load_clip_asset_async(dir.path(), 0xa1, policy);
        const auto info = clip ? a::clip_facts(*clip) : a::ClipInfo{};
        std::printf("    pending import: %llu frames, %u channels, %u Hz, %.3f s\n",
                    static_cast<unsigned long long>(info.frames), info.channels, info.rate, info.seconds());
        JAGE_CHECK(clip && a::clip_state(*clip) == a::ClipState::Pending);
        JAGE_CHECK(info.frames == 12000 && info.channels == 2 && info.rate == 48000 && info.seconds() == 0.25);
    }
    a::hold_clip_worker_for_test(false);
    std::string error;
    JAGE_CHECK(clip && a::wait_clip(clip, error) && clip->info.frames == 12000 && clip->info.channels == 2 && clip->info.rate == 48000);
    a::bind_clip_assets(nullptr);
    a::set_project_folder({});
}

// Acceptance (manual 30, "Clips of a built game"): a sealed part of the clip table and of the manifest reaches the loads once the mount grows; before, the clip derives at its load.
JAGE_TEST(loads, a_sealed_part_of_the_clip_table_and_the_manifest_is_read_when_the_mount_grows) {
    (void)offline();
    const std::string ogg_src = audio_fixture_path("tone.ogg");
    JAGE_CHECK(!ogg_src.empty());
    if (ogg_src.empty()) return;
    const jage::test::TempDir base("audio-sealed-parts", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<GrowingTree>();
    JAGE_CHECK(p::read_file(ogg_src, tree->files["assets/story/tone.ogg"]));
    tree->put("project.json", R"({"version": 1, "settings": {}})");
    tree->put("assets.manifest.json", R"({"version": 1, "default_licence": "proprietary", "entries": []})");
    const a::ClipPolicy policy;
    tree->put(a::kClipTablePath, a::clip_table_json(policy, {}, {}));
    p::mount(root, tree);
    std::string error;
    JAGE_CHECK(a::load_clip_asset(root, 0xd4, policy, error) == nullptr);
    a::ClipRef before = a::load_clip_file(p::join(root, "assets/story/tone.ogg"), policy, error);
    JAGE_CHECK(before != nullptr && before->pending != nullptr);
    if (before != nullptr) JAGE_CHECK(a::wait_clip(before, error));
    tree->put("sealed/story/assets.manifest.json", R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000d4", "path": "story/tone.ogg", "licence": "proprietary", "settings": {"load_type": "streaming"}}]})");
    tree->put("sealed/story/" + std::string(a::kClipTablePath), a::clip_table_json(policy, {}, {"assets/story/tone.ogg"}));
    tree->grew();
    const std::uint64_t derived = a::clips_derived_at_load();
    error.clear();
    const a::ClipRef by_id = a::load_clip_asset(root, 0xd4, policy, error);
    const a::ClipRef by_file = a::load_clip_file(p::join(root, "assets/story/tone.ogg"), policy, error);
    std::printf("    before the growth: no entry, derived at the load; after: %s by id, %s by file (%s)\n", by_id != nullptr ? "loaded" : "missing", by_file != nullptr ? "loaded" : "missing", error.c_str());
    JAGE_CHECK(by_id != nullptr && by_id->pending == nullptr && a::clip_info(*by_id).format == a::ClipFormat::VorbisStream);
    JAGE_CHECK(by_file != nullptr && by_file->pending == nullptr && a::clip_info(*by_file).format == a::ClipFormat::VorbisStream);
    JAGE_CHECK(a::clips_derived_at_load() == derived);
    p::unmount(root);
}

// Acceptance (manual 30, "Clips of a built game"): a part of the clip table that names a clip another part of it already names is refused whole with one Error; the first one's clip still streams.
JAGE_TEST(loads, a_clip_table_part_that_names_a_clip_again_is_refused_with_one_error) {
    (void)offline();
    const std::string ogg_src = audio_fixture_path("tone.ogg");
    JAGE_CHECK(!ogg_src.empty());
    if (ogg_src.empty()) return;
    const jage::test::TempDir base("audio-sealed-clip-twice", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<GrowingTree>();
    JAGE_CHECK(p::read_file(ogg_src, tree->files["assets/story/tone.ogg"]));
    tree->put("project.json", R"({"version": 1, "settings": {}})");
    tree->put("assets.manifest.json", R"({"version": 1, "default_licence": "proprietary", "entries": []})");
    const a::ClipPolicy policy;
    tree->put(a::kClipTablePath, a::clip_table_json(policy, {}, {}));
    tree->put("sealed/story/" + std::string(a::kClipTablePath), a::clip_table_json(policy, {}, {"assets/story/tone.ogg"}));
    tree->put("sealed/tales/" + std::string(a::kClipTablePath), a::clip_table_json(policy, {}, {"assets/story/tone.ogg"}));
    p::mount(root, tree);
    struct Errors {
        std::vector<std::string> lines;
        jage::core::DiagnosticSink before = nullptr;
        void* before_user = nullptr;
    } said;
    said.before = jage::core::diagnostic_sink(&said.before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* s = static_cast<Errors*>(u);
        if (d.severity == jage::core::Severity::Error && d.subsystem == "audio") s->lines.emplace_back(d.message);
        if (s->before != nullptr) s->before(d, s->before_user);
    }, &said);
    std::string error;
    const a::ClipRef clip = a::load_clip_file(p::join(root, "assets/story/tone.ogg"), policy, error);
    jage::core::set_diagnostic_sink(said.before, said.before_user);
    std::printf("    two parts name assets/story/tone.ogg: %zu error(s): %s; the clip %s\n", said.lines.size(), said.lines.empty() ? "(none)" : said.lines.front().c_str(), clip != nullptr && clip->pending == nullptr ? "streams" : "derives");
    JAGE_CHECK(said.lines.size() == 1 && said.lines.front().find("sealed/tales/") != std::string::npos && said.lines.front().find("assets/story/tone.ogg a second time") != std::string::npos);
    JAGE_CHECK(clip != nullptr && clip->pending == nullptr && a::clip_info(*clip).format == a::ClipFormat::VorbisStream);
    p::unmount(root);
}
