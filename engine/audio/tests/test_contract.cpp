// SilentFuture's audio library's play tests (PlaybackPlayTests, DuckingAndOcclusionPlayTests, EnvironmentProbingPlayTests, MusicPlayTests)
// on the native engine: the same scenarios, numbers and tolerances, on the offline device in lockstep with the frames.
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <string>

#include "director.hpp"
#include "jage/audio/audio.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/test/tolerance.hpp"

namespace a = jage::audio;

namespace {

a::Engine& fresh() {
    a::Engine& e = a::engine();
    if (!e.running() || e.device_info().backend != "offline") {
        a::EngineDesc d;
        d.device = "offline";
        std::string error;
        JAGE_CHECK(e.start(d, error));
    }
    e.reset();
    e.set_roll_source([] { return 0.5f; });
    e.set_listener(a::Listener{}, true);
    return e;
}

// AudioClip.Create(name, 44100 * seconds, 1, 44100) filled with sin(i * 0.05) * 0.2
a::ClipRef tone_clip(float seconds) {
    jage::assets::AudioClip c;
    c.sample_rate = 44100;
    c.channels = 1;
    c.samples.resize(static_cast<std::size_t>(std::max(1.0f, std::round(44100 * seconds))));
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = std::sin(static_cast<float>(i) * 0.05f) * 0.2f;
    std::string error;
    return a::make_clip(c, a::ClipFormat::Float32, "tone", error);
}

a::SoundGroupDesc group(const char* id, bool loop, float seconds = 0.15f) {
    a::SoundGroupDesc g;
    g.id = id;
    g.params.loop = loop;
    g.params.spatial = a::SpatialMode::ThreeD;
    g.params.max_distance = 25;
    g.variations.push_back(a::Variation{tone_clip(seconds)});
    return g;
}

void wait(a::Engine& e, double seconds) {
    const int frames = static_cast<int>(std::ceil(seconds * 60 - 1e-9));
    for (int i = 0; i < frames; ++i) e.frame(1.0 / 60);
}

a::PlayOptions at(float x, float y = 0, float z = 0) {
    a::PlayOptions o;
    o.position = {x, y, z};
    return o;
}

template <typename T> bool near(T v, double expect, double within) { return std::fabs(static_cast<double>(v) - expect) <= within; }

}  // namespace

JAGE_TEST(playback, surface_stops_hold_or_blend_without_a_gain_jump) {
    const a::SurfaceLayer layer{1, {1, 0.8f}, {2, 0.6f}, {3, 0.4f}};
    const auto at_moisture = [&](float t) { return a::mix_surface({&layer, 1}, t); };
    const auto dry = at_moisture(-1), damp = at_moisture(0.5f), wet = at_moisture(2);
    JAGE_CHECK(dry.count == 1 && dry.voices[0].id == 1 && dry.voices[0].gain == 0.8f);
    JAGE_CHECK(damp.count == 1 && damp.voices[0].id == 2 && damp.voices[0].gain == 0.6f);
    JAGE_CHECK(wet.count == 1 && wet.voices[0].id == 3 && wet.voices[0].gain == 0.4f);
    JAGE_CHECK(at_moisture(std::numeric_limits<float>::quiet_NaN()).count == 0);
    for (const auto& profile : {layer, a::SurfaceLayer{1, layer.dry, {}, layer.wet}}) {
        std::array<float, 3> previous{};
        for (int step = 0; step <= 256; ++step) {
            const float t = static_cast<float>(step) / 256;
            const auto result = a::mix_surface({&profile, 1}, t);
            std::array<float, 3> gains{};
            float power = 0;
            for (std::uint32_t j = 0; j < result.count; ++j) {
                const auto cue = result.voices[j];
                if (cue.id >= 1 && cue.id <= gains.size()) gains[cue.id - 1] = cue.gain;
                power += cue.gain * cue.gain;
            }
            const float expected = !profile.damp.id ? std::lerp(0.64f, 0.16f, t)
                                 : t < 0.5f ? std::lerp(0.64f, 0.36f, 2 * t) : std::lerp(0.36f, 0.16f, 2 * t - 1);
            JAGE_CHECK(std::abs(power - expected) < 1e-6f);
            const float limit = 0.8f * std::sqrt((profile.damp.id ? 2.0f : 1.0f) / 256) + 1e-6f;
            for (std::size_t j = 0; j < gains.size(); ++j)
                JAGE_CHECK(step == 0 || std::abs(gains[j] - previous[j]) <= limit);
            previous = gains;
        }
    }
    const a::SurfaceLayer patch[]{{1, {7}, {}, {9}}, {1, {}, {}, {}}, {2, {7}, {}, {}}, {0, {3}, {}, {}}};
    const auto mix = a::mix_surface(patch, 0.75f);
    JAGE_CHECK(mix.count == 2 && mix.voices[0].id == 7 && mix.voices[1].id == 9);
    JAGE_CHECK(std::abs(mix.voices[0].gain - std::sqrt(0.75f)) < 1e-6f && mix.voices[1].gain == 0.5f);
}

JAGE_TEST(playback, four_mixed_surfaces_need_at_most_eight_voices_and_no_allocations) {
    const a::SurfaceLayer patch[]{{1, {1}, {2}, {3}}, {1, {4}, {5}, {6}}, {1, {7}, {8}, {9}}, {1, {10}, {11}, {12}}};
    const auto warm = a::mix_surface(patch, 0.75f);
    JAGE_CHECK(warm.count == 8 && warm.voices[0].id == 2 && warm.voices[7].id == 12);
    jage::test_alloc::start();
    std::uint32_t voices = 0;
    for (int i = 0; i < 1000; ++i) voices += a::mix_surface(patch, i % 2 ? 0.25f : 0.75f).count;
    const auto count = jage::test_alloc::stop().count;
    JAGE_CHECK(voices == 8000);
    std::printf("    1000 surface mixes: %llu allocations\n", static_cast<unsigned long long>(count));
    if (jage::test_alloc::counts()) JAGE_CHECK(count == 0);
}

JAGE_TEST(playback, one_shots_reuse_pooled_voices) {
    a::Engine& e = fresh();
    const a::GroupId g = e.define_group(group("test.pool", false, 0.1f));
    const a::VoiceHandle first = e.play(g, at(0));
    JAGE_CHECK(first.valid());
    JAGE_CHECK(e.pool_size() == 1);
    wait(e, 0.3);
    JAGE_CHECK(!e.active(first));  // the one-shot must have finished
    const a::VoiceHandle second = e.play(g, at(0));
    JAGE_CHECK(second.valid() && second.index == first.index);  // finished voices are reused, not leaked
    JAGE_CHECK(e.pool_size() == 1);
}

JAGE_TEST(playback, voice_limit_steals_the_oldest) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d = group("test.limit", true);
    d.voice_limit = 2;
    d.stealing = a::VoiceStealing::Oldest;
    const a::GroupId g = e.define_group(d);
    const a::VoiceHandle first = e.play(g, at(0));
    e.frame(1.0 / 60);
    const a::VoiceHandle second = e.play(g, at(1));
    e.frame(1.0 / 60);
    JAGE_CHECK(e.active_voices(g) == 2);
    const a::VoiceHandle third = e.play(g, at(0, 0, 1));
    JAGE_CHECK(third.valid() && third.index == first.index);  // the oldest voice is stolen at the limit
    JAGE_CHECK(e.active_voices(g) == 2);                       // the limit holds after stealing
    JAGE_CHECK(e.active(second));                              // the younger voice survives
}

JAGE_TEST(playback, voice_limit_none_refuses_new_plays) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d = group("test.refuse", true);
    d.voice_limit = 1;
    d.stealing = a::VoiceStealing::None;
    const a::GroupId g = e.define_group(d);
    JAGE_CHECK(e.play(g, at(0)).valid());
    e.frame(1.0 / 60);
    JAGE_CHECK(!e.play(g, at(1)).valid());  // with stealing None the limit refuses instead of stealing
    JAGE_CHECK(e.active_voices(g) == 1);
}

JAGE_TEST(playback, voice_limit_holds_while_the_pool_has_an_idle_voice) {
    a::Engine& e = fresh();
    const a::GroupId shot = e.define_group(group("test.idle.shot", false, 0.05f));
    JAGE_CHECK(e.play(shot, at(0)).valid());
    wait(e, 0.25);
    a::SoundGroupDesc d = group("test.idle.limit", true);
    d.voice_limit = 1;
    d.stealing = a::VoiceStealing::None;
    const a::GroupId g = e.define_group(d);
    JAGE_CHECK(e.play(g, at(0)).valid());
    e.frame(1.0 / 60);
    JAGE_CHECK(e.play(shot, at(0)).valid());  // other groups still get voices
    wait(e, 0.25);
    JAGE_CHECK(!e.play(g, at(1)).valid());     // an idle pooled voice must not let a group exceed its limit
    JAGE_CHECK(e.active_voices(g) == 1);
}

JAGE_TEST(playback, global_cap_steals_the_worst_voice_and_refuses_lower_priority) {
    a::Engine& e = fresh();
    e.set_max_voices(3);
    a::SoundGroupDesc ambient = group("test.cap.ambient", true);
    ambient.params.priority = 200;
    ambient.voice_limit = 10;
    const a::GroupId amb = e.define_group(ambient);
    for (int i = 0; i < 3; ++i) {
        JAGE_CHECK(e.play(amb, at(static_cast<float>(i))).valid());
        e.frame(1.0 / 60);
    }
    a::SoundGroupDesc important = group("test.cap.important", true);
    important.params.priority = 10;
    JAGE_CHECK(e.play(e.define_group(important), at(0)).valid());  // a higher-priority play steals at the global cap
    JAGE_CHECK(e.active_voices(amb) == 2);
    a::SoundGroupDesc trivial = group("test.cap.trivial", true);
    trivial.params.priority = 250;
    JAGE_CHECK(!e.play(e.define_group(trivial), at(0)).valid());  // a play worse than every active voice is refused at the cap
    JAGE_CHECK(e.stats().voices <= 3);
    JAGE_CHECK(e.pool_size() <= 3);  // the pool never grows past the cap
}

JAGE_TEST(playback, volume_and_pitch_scale_drive_a_running_voice_and_reset_on_reuse) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d = group("test.scale.engine", true);
    d.variations[0].pitch_min = d.variations[0].pitch_max = 1.2f;
    const a::GroupId g = e.define_group(d);
    a::PlayOptions o = at(0);
    o.volume_scale = 0.5f;
    o.pitch_scale = 1.5f;
    const a::VoiceHandle v = e.play(g, o);
    JAGE_CHECK(v.valid());
    const float full = e.voice(v).current_gain / 0.5f;
    JAGE_CHECK(near(e.voice(v).pitch, 1.8, 0.0001));  // pitch scale multiplies the rolled pitch
    e.set_volume_scale(v, 0.25f);
    e.set_pitch_scale(v, 0.5f);
    e.frame(1.0 / 60);
    e.frame(1.0 / 60);
    JAGE_CHECK(near(e.voice(v).current_gain, static_cast<double>(full) * 0.25, 0.0001));  // the per-frame tick keeps the runtime volume scale
    JAGE_CHECK(near(e.voice(v).pitch, 0.6, 0.0001));
    e.stop(v);
    const a::VoiceHandle reused = e.play(g, at(0));
    JAGE_CHECK(reused.index == v.index);  // the pooled voice is reused
    JAGE_CHECK(e.voice(reused).volume_scale == 1.0f && e.voice(reused).pitch_scale == 1.0f);
    JAGE_CHECK(near(e.voice(reused).pitch, 1.2, 0.0001));  // a new play starts from the rolled pitch
}

JAGE_TEST(playback, retrigger_interval_drops_rapid_repeats) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d = group("test.retrigger", false);
    d.min_retrigger = 0.5f;
    const a::GroupId g = e.define_group(d);
    JAGE_CHECK(e.play(g, at(0)).valid());
    JAGE_CHECK(!e.play(g, at(0)).valid());  // a play inside the retrigger interval is dropped
    wait(e, 0.6);
    JAGE_CHECK(e.play(g, at(0)).valid());   // after the interval the group fires again
}

JAGE_TEST(playback, far_loops_virtualize_and_come_back) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d = group("test.virtual", true);
    d.params.max_distance = 10;
    const a::VoiceHandle v = e.play(e.define_group(d), at(100));
    JAGE_CHECK(v.valid());  // loops always start, even out of range
    for (int i = 0; i < 120 && !e.voice(v).virtualized; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(e.voice(v).virtualized);  // an out-of-range loop parks
    JAGE_CHECK(!e.voice(v).real);        // a parked loop holds no mixer voice
    JAGE_CHECK(e.active(v));             // a parked loop still counts as active
    a::Listener l;
    l.position = {95, 0, 0};
    e.set_listener(l, true);
    for (int i = 0; i < 120 && e.voice(v).virtualized; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(!e.voice(v).virtualized);  // the loop unparks in range
    JAGE_CHECK(e.voice(v).real);
}

JAGE_TEST(playback, far_one_shots_never_take_a_voice) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d = group("test.cull", false);
    d.params.max_distance = 10;
    JAGE_CHECK(!e.play(e.define_group(d), at(500)).valid());  // a one-shot nobody can hear is culled
    JAGE_CHECK(e.pool_size() == 0);
}

JAGE_TEST(playback, bus_and_user_volumes_drive_the_voice_gain) {
    a::Engine& e = fresh();
    a::BusDesc master;
    master.id = "master";
    master.volume = 0.8f;
    (void)e.define_bus(master);
    a::BusDesc sfx;
    sfx.id = "sfx";
    sfx.volume = 0.5f;
    sfx.parent = "master";
    (void)e.define_bus(sfx);
    a::SoundGroupDesc d = group("test.gain", true);
    d.params.bus = "sfx";
    e.set_user_volume("sfx", 0.5f);
    const a::VoiceHandle v = e.play(e.define_group(d), at(0));
    e.frame(1.0 / 60);
    JAGE_CHECK(near(e.voice(v).current_gain, 0.2, 0.001));  // authored 0.8 * 0.5, user 0.5
    JAGE_CHECK(near(e.buses()[e.find_bus("sfx")].effective, 0.2, 0.001));  // the mixer's bus chain carries the same gain
}

// Rule (manual 30): a group's stop takes every voice of that group, the one played in the frame of the stop too, and no other voice.
JAGE_TEST(playback, stopping_a_group_stops_its_voices_and_no_other) {
    a::Engine& e = fresh();
    a::BusDesc weather, sfx;
    weather.id = "weather";
    sfx.id = "sfx";
    (void)e.define_bus(weather);
    (void)e.define_bus(sfx);
    a::SoundGroupDesc first = group("test.stop.first", true);
    first.params.bus = "weather";
    first.params.occludable = false;
    a::SoundGroupDesc second = group("test.stop.second", true);
    second.params.bus = "sfx";
    second.params.occludable = false;
    const a::GroupId g1 = e.define_group(first);
    const a::GroupId g2 = e.define_group(second);
    for (int i = 0; i < 3; ++i) (void)e.play(g1, at(0));
    const a::VoiceHandle o1 = e.play(g2, at(0));
    const a::VoiceHandle o2 = e.play(g2, at(0));
    a::PlaybackParams flat;
    flat.spatial = a::SpatialMode::TwoD;
    flat.loop = true;
    const a::VoiceHandle clip = e.play(tone_clip(0.15f), flat);
    wait(e, 0.1);
    const int music = e.stats().music;
    (void)e.play(g1, at(0));
    const int stopped = e.stop_group(g1);
    const int left = e.active_voices(g1);
    e.frame(1.0 / 60);
    const a::Stats st = e.stats();
    const int on_weather = e.buses()[e.find_bus("weather")].voices;
    std::printf("stop_group: %d stopped, %d left in the group; after a frame: %d on its bus, real %d, music %d (was %d)\n", stopped, left, on_weather, st.real, st.music, music);
    JAGE_CHECK(stopped == 4 && left == 0);
    JAGE_CHECK(on_weather == 0 && st.real == 3 && st.music == music);
    JAGE_CHECK(e.active(o1) && e.voice(o1).real && e.active(o2) && e.voice(o2).real && e.active(clip) && e.voice(clip).real);
    JAGE_CHECK(e.stop_group(0) == 0 && e.active(clip));
}

// Rule (manual 30): the stop selects by group, not by bus: another group's voices on the same bus keep playing.
JAGE_TEST(playback, a_group_stop_leaves_another_group_on_the_same_bus_playing) {
    a::Engine& e = fresh();
    a::BusDesc weather;
    weather.id = "weather";
    (void)e.define_bus(weather);
    a::SoundGroupDesc thunder = group("test.stop.thunder", true);
    thunder.params.bus = "weather";
    thunder.params.occludable = false;
    a::SoundGroupDesc rain = group("test.stop.rain", true);
    rain.params.bus = "weather";
    rain.params.occludable = false;
    const a::GroupId g1 = e.define_group(thunder);
    const a::GroupId g2 = e.define_group(rain);
    for (int i = 0; i < 2; ++i) (void)e.play(g1, at(0));
    const a::VoiceHandle r1 = e.play(g2, at(0));
    const a::VoiceHandle r2 = e.play(g2, at(0));
    wait(e, 0.1);
    const int stopped = e.stop_group(g1);
    e.frame(1.0 / 60);
    const int on_bus = e.buses()[e.find_bus("weather")].voices;
    std::printf("two groups on one bus: %d stopped; after a frame: first %d, second %d, %d on the bus, real %d\n", stopped, e.active_voices(g1), e.active_voices(g2), on_bus,
                e.stats().real);
    JAGE_CHECK(stopped == 2 && e.active_voices(g1) == 0 && e.active_voices(g2) == 2 && on_bus == 2 && e.stats().real == 2);
    JAGE_CHECK(e.active(r1) && e.voice(r1).real && e.active(r2) && e.voice(r2).real);
}

// Rule (manual 30): a group's stop takes a held voice, which then never starts, and a voice parked for gain 0, which never returns.
JAGE_TEST(playback, a_stopped_group_takes_its_held_and_parked_voices_with_it) {
    a::Engine& e = fresh();
    a::BusDesc sfx;
    sfx.id = "sfx";
    (void)e.define_bus(sfx);
    a::SoundGroupDesc d = group("test.stop.held", true);
    d.params.bus = "sfx";
    d.params.occludable = false;
    const a::GroupId g = e.define_group(d);
    a::PlayOptions held = at(0);
    held.hold = true;
    const a::VoiceHandle h = e.play(g, held);
    e.set_user_volume("sfx", 0);
    const a::VoiceHandle parked = e.play(g, at(0));
    const bool was_parked = e.active(parked) && !e.voice(parked).real;
    const int stopped = e.stop_group(g);
    const bool started = e.start_held(h);
    e.set_user_volume("sfx", 1);
    wait(e, 0.2);
    const a::Stats st = e.stats();
    std::printf("a held and a parked voice: %d stopped, start_held %d; after volume 1 and 0.2 s: real %d, voices %d\n", stopped, started ? 1 : 0, st.real, st.voices);
    JAGE_CHECK(was_parked && stopped == 2 && !started);
    JAGE_CHECK(st.real == 0 && st.voices == 0);
}

// The stop walks the pool and builds nothing: a frame that stops a group allocates nothing.
JAGE_TEST(playback, a_frame_that_stops_a_group_allocates_nothing) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d1 = group("test.stop.alloc.a", true);
    d1.params.occludable = false;
    a::SoundGroupDesc d2 = group("test.stop.alloc.b", true);
    d2.params.occludable = false;
    const a::GroupId g1 = e.define_group(d1);
    const a::GroupId g2 = e.define_group(d2);
    for (int i = 0; i < 8; ++i) {
        (void)e.play(g1, at(0));
        (void)e.play(g2, at(0));
    }
    for (int i = 0; i < 10; ++i) e.frame(1.0 / 60);
    int first = -1, rest = 0;
    jage::test_alloc::start();
    for (int i = 0; i < 100; ++i) {
        const int n = e.stop_group(g1);
        if (i == 0) first = n;
        else rest += n;
        e.frame(1.0 / 600);
    }
    const std::uint64_t count = jage::test_alloc::stop().count;
    std::printf("100 frames with a group stop: %d stopped by the first, %d by the rest, %llu allocations\n", first, rest, static_cast<unsigned long long>(count));
    JAGE_CHECK(first == 8 && rest == 0 && e.active_voices(g2) == 8);
    if (jage::test_alloc::counts()) JAGE_CHECK(count == 0);
    else std::printf("    %s: the allocation assertion skipped\n", jage::test_alloc::not_counted());
}

namespace {

a::SoundGroupDesc footstep(const char* id = "footstep") {
    a::SoundGroupDesc g;
    g.id = id;
    g.params.spatial = a::SpatialMode::TwoD;
    for (int i = 0; i < 4; ++i) g.variations.push_back(a::Variation{tone_clip(0.1f), 1, 0.5f, 1.5f, 0.25f, 1});
    return g;
}

struct Roll { int variation; float pitch, volume; };
constexpr Roll kFootstep[8] = {
    {2, 0x1.f804dep-1f, 0x1.9b5224p-1f}, {3, 0x1.76a05cp+0f, 0x1.02628ap-1f},
    {0, 0x1.38ec5ap-1f, 0x1.21e9cep-1f}, {1, 0x1.219edp-1f, 0x1.3663bp-2f},
    {0, 0x1.310152p-1f, 0x1.0f408cp-1f}, {0, 0x1.5ea0a6p-1f, 0x1.16f752p-2f},
    {2, 0x1.73e944p+0f, 0x1.1ff2b4p-2f}, {3, 0x1.4d834ep-1f, 0x1.5a593cp-2f},
};

Roll rolled(a::Engine& e, a::GroupId g, a::VoiceHandle h) {
    const a::Engine::Impl::Voice& v = e.impl().pool[h.index];
    int variation = -1;
    for (std::size_t i = 0; i < e.group(g)->variations.size(); ++i)
        if (e.group(g)->variations[i].clip == v.clip) variation = static_cast<int>(i);
    return Roll{variation, v.rolled_pitch, v.variation_volume};
}

bool same(const Roll& x, const Roll& y) { return x.variation == y.variation && x.pitch == y.pitch && x.volume == y.volume; }

bool plays_match(a::Engine& e, a::GroupId g, int first, int count) {
    bool ok = true;
    for (int n = first; n < first + count; ++n) {
        const a::VoiceHandle h = e.play(g);
        const Roll r = h.valid() ? rolled(e, g, h) : Roll{-1, 0, 0};
        std::printf("    play %d: variation %d, pitch %a, volume %a\n", n, r.variation, static_cast<double>(r.pitch), static_cast<double>(r.volume));
        ok = ok && same(r, kFootstep[n]);
        e.stop(h);
    }
    return ok;
}

}  // namespace

// Group rolls come from the engine's Philox stream, bit-identical across platforms.
JAGE_TEST(playback, group_rolls_are_the_engines_stream_on_every_platform) {
    a::Engine e;
    JAGE_CHECK(plays_match(e, e.define_group(footstep()), 0, 8));
    a::Engine bare;
    const a::GroupId g = bare.define_group(footstep(""));
    const a::VoiceHandle p0 = bare.play(g), p1 = bare.play(g);
    JAGE_CHECK(g == 1 && rolled(bare, g, p0).variation == 2 && rolled(bare, g, p1).variation == 1);
    a::SoundGroupDesc sensitive = footstep();
    for (a::Variation& v : sensitive.variations) { v.volume_min = 0.7f; v.volume_max = 1.0f; }
    a::Engine sens;
    const a::GroupId sg = sens.define_group(sensitive);
    const a::VoiceHandle sv = sens.play(sg);
    const float vol0 = rolled(sens, sg, sv).volume;
    std::printf("    sensitive volume [0.7, 1.0] play 0: %a\n", static_cast<double>(vol0));
    const float pinned = 0x1.d7ba74p-1f;
    JAGE_CHECK(jage::test::check_within("sensitive volume", std::span<const float>(&vol0, 1), std::span<const float>(&pinned, 1), jage::test::Tolerance{0, 0, 4}));
}

// Separate engines and repeated resets each start the group stream at play 0.
JAGE_TEST(playback, rolls_repeat_across_engines_and_resets) {
    a::Engine first;
    JAGE_CHECK(plays_match(first, first.define_group(footstep()), 0, 8));
    a::Engine second;
    JAGE_CHECK(plays_match(second, second.define_group(footstep()), 0, 8));
    for (int run = 0; run < 2; ++run) {
        first.reset();
        JAGE_CHECK(plays_match(first, first.define_group(footstep()), 0, 8));
    }
}

// Plays of other groups, including refused ones, never shift another group's numbers.
JAGE_TEST(playback, one_groups_plays_do_not_move_anothers) {
    a::Engine e;
    e.set_listener(a::Listener{}, true);
    const a::GroupId steps = e.define_group(footstep());
    a::SoundGroupDesc click = footstep("click");
    click.min_retrigger = 10;
    const a::GroupId clicks = e.define_group(click);
    a::SoundGroupDesc far = footstep("far");
    far.params.spatial = a::SpatialMode::ThreeD;
    far.params.max_distance = 5;
    const a::GroupId fars = e.define_group(far);
    bool ok = true;
    for (int n = 0; n < 8; ++n) {
        (void)e.play(clicks);
        (void)e.play(fars, at(0, 0, -100));
        ok = ok && plays_match(e, steps, n, 1);
    }
    JAGE_CHECK(ok);
}

// A refused play of a group still advances that group's roll counter.
JAGE_TEST(playback, a_refused_play_still_advances_the_groups_stream) {
    a::Engine e;
    a::SoundGroupDesc g = footstep();
    g.min_retrigger = 1.0f;
    const a::GroupId id = e.define_group(g);
    JAGE_CHECK(plays_match(e, id, 0, 1));
    JAGE_CHECK(!e.play(id).valid());
    e.frame(2.0);
    JAGE_CHECK(plays_match(e, id, 2, 1));
}

// Clearing a test roll source returns to the group's stream at its current play count.
JAGE_TEST(playback, a_cleared_roll_source_returns_to_the_stream) {
    a::Engine e;
    const a::GroupId g = e.define_group(footstep());
    e.set_roll_source([] { return 0.5f; });
    for (int n = 0; n < 2; ++n) {
        const a::VoiceHandle h = e.play(g);
        JAGE_CHECK(rolled(e, g, h).pitch == 1.0f);
        e.stop(h);
    }
    e.set_roll_source({});
    JAGE_CHECK(plays_match(e, g, 2, 3));
}

JAGE_TEST(ducking, voice_bus_ducks_music_bus_and_releases) {
    a::Engine& e = fresh();
    a::BusDesc music;
    music.id = "music";
    (void)e.define_bus(music);
    a::BusDesc voice;
    voice.id = "voice";
    voice.ducks.push_back(a::DuckRule{"music", 0.2f, 0.05f, 0.05f, 0.15f});
    (void)e.define_bus(voice);
    a::SoundGroupDesc m = group("test.duck.music", true);
    m.params.bus = "music";
    m.params.occludable = false;
    a::SoundGroupDesc n = group("test.duck.voice", true);
    n.params.bus = "voice";
    n.params.occludable = false;
    const a::VoiceHandle mv = e.play(e.define_group(m), at(0));
    wait(e, 0.1);
    JAGE_CHECK(near(e.voice(mv).current_gain, 1, 0.01));  // music plays at full gain before the trigger
    const a::VoiceHandle trigger = e.play(e.define_group(n), at(0));
    wait(e, 0.4);
    JAGE_CHECK(near(e.voice(mv).current_gain, 0.2, 0.05));  // the voice bus pulls the music bus down to the duck gain
    JAGE_CHECK(near(e.buses()[e.find_bus("music")].effective, 0.2, 0.05));
    JAGE_CHECK(near(e.voice(trigger).current_gain, 1, 0.01));  // the trigger itself is never ducked
    e.stop(trigger);
    wait(e, 0.8);
    JAGE_CHECK(near(e.voice(mv).current_gain, 1, 0.05));  // after hold plus release the music recovers
}

// Rule (manual 30): the duck's hold and release run on the director's frame seconds under the engine's pause and under a host's hold.
JAGE_TEST(ducking, the_duck_releases_on_the_frames_seconds_under_a_pause_and_under_a_hosts_hold) {
    a::Engine& e = fresh();
    a::BusDesc music;
    music.id = "music";
    (void)e.define_bus(music);
    a::BusDesc voice;
    voice.id = "voice";
    voice.ducks.push_back(a::DuckRule{"music", 0.2f, 0.05f, 0.05f, 0.15f});
    (void)e.define_bus(voice);
    a::SoundGroupDesc m = group("test.freeze.music", true);
    m.params.bus = "music";
    m.params.occludable = false;
    a::SoundGroupDesc n = group("test.freeze.trigger", true);
    n.params.bus = "voice";
    n.params.occludable = false;
    const a::GroupId trigger = e.define_group(n);
    (void)e.play(e.define_group(m), at(0));
    const auto duck = [&] { return e.buses()[e.find_bus("music")].duck_gain; };
    (void)e.play(trigger, at(0));
    wait(e, 0.4);
    const float ducked = duck();
    e.set_paused(true);
    (void)e.stop_group(trigger);
    wait(e, 0.8);
    const float paused = duck();
    const bool was_paused = e.paused();
    e.set_paused(false);
    (void)e.play(trigger, at(0));
    wait(e, 0.4);
    const float ducked_again = duck();
    e.hold(a::HoldReason::Splash, true);
    (void)e.stop_group(trigger);
    wait(e, 0.8);
    const float held = duck();
    const bool was_held = e.held(a::HoldReason::Splash);
    e.hold(a::HoldReason::Splash, false);
    std::printf("the music bus's duck: %.3f ducked, %.3f after 0.8 s paused; %.3f ducked again, %.3f after 0.8 s held\n", static_cast<double>(ducked), static_cast<double>(paused),
                static_cast<double>(ducked_again), static_cast<double>(held));
    JAGE_CHECK(near(ducked, 0.2, 0.05) && near(paused, 1, 0.05) && was_paused);
    JAGE_CHECK(near(ducked_again, 0.2, 0.05) && near(held, 1, 0.05) && was_held);
}

JAGE_TEST(occlusion, wall_muffles_the_voice_until_the_path_clears) {
    a::Engine& e = fresh();
    a::SoundGroupDesc d = group("test.occlusion", true);
    d.params.occludable = true;
    d.params.occluded_volume = 0.5f;
    d.params.occluded_lowpass_hz = 1000;
    const a::VoiceHandle v = e.play(e.define_group(d), at(6));
    wait(e, 0.4);
    JAGE_CHECK(near(e.voice(v).occlusion_clarity, 1, 0.01));  // clear line of sight
    JAGE_CHECK(near(e.voice(v).current_gain, 1, 0.01));
    a::OccluderBox wall;  // a unit cube at (3, 0, 0) scaled to 0.5 x 6 x 6
    for (int i = 0; i < 16; ++i) wall.world[i] = 0;
    wall.world[0] = 0.5f;
    wall.world[5] = 6;
    wall.world[10] = 6;
    wall.world[12] = 3;
    wall.world[15] = 1;
    e.set_occluders(std::vector{wall});
    wait(e, 0.6);
    JAGE_CHECK(e.voice(v).occlusion_clarity < 0.1f);           // the wall blocks the listener-to-voice line
    JAGE_CHECK(near(e.voice(v).current_gain, 0.5, 0.05));      // occlusion pulls the gain to the authored occluded volume
    JAGE_CHECK(e.voice(v).lowpass_hz > 0);                     // occlusion engages the low-pass
    JAGE_CHECK(e.voice(v).lowpass_hz < 5000);                  // the cutoff heads toward the authored occluded value
    e.set_occluders({});
    wait(e, 0.6);
    JAGE_CHECK(e.voice(v).occlusion_clarity > 0.9f);  // the path cleared
    JAGE_CHECK(near(e.voice(v).current_gain, 1, 0.05));
    JAGE_CHECK(e.voice(v).lowpass_hz == 0);           // full clarity disables the filter
}

namespace {
a::OccluderBox slab(float x, float y, float z, float sx, float sy, float sz) {
    a::OccluderBox b;
    for (int i = 0; i < 16; ++i) b.world[i] = 0;
    b.world[0] = sx;
    b.world[5] = sy;
    b.world[10] = sz;
    b.world[12] = x;
    b.world[13] = y;
    b.world[14] = z;
    b.world[15] = 1;
    return b;
}
std::vector<a::OccluderBox> room(bool opening) {
    std::vector<a::OccluderBox> walls = {slab(0, 3.2f, 0, 8, 0.5f, 8), slab(0, -3.2f, 0, 8, 0.5f, 8), slab(-3.2f, 0, 0, 0.5f, 8, 8), slab(3.2f, 0, 0, 0.5f, 8, 8),
                                         slab(0, 0, -3.2f, 8, 8, 0.5f), slab(0, 0, 3.2f, 8, 8, 0.5f)};
    if (opening) walls.erase(walls.begin() + 3);  // the +x slab
    return walls;
}
a::Engine& prober() {
    a::Engine& e = fresh();
    a::ProbeDesc p;
    p.enabled = true;
    p.distance = 30;
    p.ray_count = 16;
    p.rays_per_frame = 16;
    p.smoothing = 0.1f;
    e.set_probe(p);
    return e;
}
void wait_estimates(a::Engine& e, std::uint64_t fans) {
    const std::uint64_t start = e.estimates();
    for (int i = 0; i < 300 && e.estimates() < start + fans; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(e.estimates() >= start + fans);  // the prober keeps producing estimates
}
}  // namespace

// Acceptance (manual 30, "Occlusion"): a registered ray query joins the occluder boxes, the nearer hit counts; nullptr removes it.
JAGE_TEST(occlusion, a_registered_ray_query_joins_the_occluder_boxes) {
    a::Engine& e = fresh();
    a::set_ray_query([](void*, a::Vec3, a::Vec3, float max_distance, std::uint32_t, float& d) { if (max_distance < 4) return false; d = 4; return true; }, nullptr);
    const a::Vec3 o{0, 0, 0}, x{1, 0, 0};
    float d = 0;
    JAGE_CHECK(e.ray(o, x, 10, ~0u, d) && near(d, 4, 1e-5));  // the query alone
    e.set_occluders(std::vector{slab(3, 0, 0, 0.5f, 6, 6)});
    JAGE_CHECK(e.ray(o, x, 10, ~0u, d) && near(d, 2.75, 1e-4));  // a nearer box
    e.set_occluders(std::vector{slab(6, 0, 0, 0.5f, 6, 6)});
    JAGE_CHECK(e.ray(o, x, 10, ~0u, d) && near(d, 4, 1e-5));  // the nearer query hit
    a::set_ray_query(nullptr, nullptr);
    JAGE_CHECK(e.ray(o, x, 10, ~0u, d) && near(d, 5.75, 1e-4));  // the boxes alone again
    e.set_occluders({});
    JAGE_CHECK(!e.ray(o, x, 10, ~0u, d));
}

JAGE_TEST(probing, open_field_stays_dry) {
    a::Engine& e = prober();
    wait_estimates(e, 2);
    JAGE_CHECK(e.estimate().enclosure < 0.2f);
    JAGE_CHECK(!e.environment().probe);  // no reverb in the open
}

JAGE_TEST(probing, closed_room_enables_reverb_opening_points_at_the_hole) {
    a::Engine& e = prober();
    e.set_occluders(room(false));
    wait_estimates(e, 3);
    wait(e, 0.5);
    JAGE_CHECK(e.estimate().enclosure > 0.9f);  // the box reads as a sealed room
    JAGE_CHECK(e.environment().probe);          // a sealed room turns the reverb on
    JAGE_CHECK(e.estimate().level_mb() > -2000);// clearly wet
    e.set_occluders(room(true));
    wait_estimates(e, 3);
    JAGE_CHECK(e.estimate().enclosure < 0.95f);
    JAGE_CHECK(e.estimate().opening.x > 0.5f);  // the opening leans toward the missing wall
}

namespace {
a::Stem stem(const char* id, bool audible = true, float volume = 1) {
    a::Stem s;
    s.id = id;
    s.clip = tone_clip(0.5f);
    s.start_audible = audible;
    s.volume = volume;
    return s;
}
a::TrackId track(a::Engine& e, const char* id, std::vector<a::Stem> stems, const char* bus = "") {
    a::MusicTrackDesc t;
    t.id = id;
    t.bus = bus;
    t.stems = std::move(stems);
    return e.define_track(t);
}
void wait_stem_start(a::Engine& e) { wait(e, e.desc().schedule_lead + 0.1); }
}  // namespace

// Shuffled playlist orders come from core::shuffle and restart from pass 0 after reset.
JAGE_TEST(music, a_shuffled_playlist_has_the_pinned_order) {
    a::Engine e;
    a::PlaylistDesc list;
    for (int i = 0; i < 8; ++i) {
        a::MusicTrackDesc t;
        t.id = "track" + std::to_string(i);
        list.tracks.push_back(e.define_track(t));
    }
    list.shuffle = true;
    list.repeat = true;
    const auto orders = [&](int passes) {
        std::string text;
        e.music().play_playlist(list);
        for (int k = 0; k < 8 * passes; ++k) {
            text += std::to_string(e.music().current() - 1) + (k % 8 == 7 ? "|" : " ");
            e.music().next();
        }
        return text;
    };
    const std::string three = orders(3);
    std::printf("    three orders: %s\n", three.c_str());
    JAGE_CHECK(three == "2 3 5 4 0 7 1 6|3 0 7 4 1 2 5 6|6 7 1 2 3 0 5 4|");
    e.reset();
    for (int i = 0; i < 8; ++i) {
        a::MusicTrackDesc t;
        t.id = "track" + std::to_string(i);
        (void)e.define_track(t);
    }
    JAGE_CHECK(orders(1) == "2 3 5 4 0 7 1 6|");
}

// A playlist's order follows the game's calls: how often an earlier playlist wrapped on the clock does not move it.
JAGE_TEST(music, a_later_playlists_order_does_not_follow_an_earlier_ones_wraps) {
    const auto later_order = [](double seconds_of_a) {
        a::Engine e;
        a::PlaylistDesc first, later;
        for (int i = 0; i < 8; ++i) {
            a::MusicTrackDesc t;
            t.id = "track" + std::to_string(i);
            const a::TrackId id = e.define_track(t);
            if (i < 2) first.tracks.push_back(id);
            later.tracks.push_back(id);
        }
        first.shuffle = later.shuffle = true;
        first.crossfade = later.crossfade = 0;
        first.entry_seconds = 1;
        e.music().play_playlist(first);
        for (double t = 0; t < seconds_of_a; t += 0.25) e.frame(0.25);
        e.music().play_playlist(later);
        std::string text;
        for (int k = 0; k < 8; ++k) {
            text += std::to_string(e.music().current() - 1) + " ";
            e.music().next();
        }
        return text;
    };
    const std::string none = later_order(1.5), two = later_order(5.5);
    std::printf("    later playlist after 1.5 s of the first: %s; after 5.5 s: %s\n", none.c_str(), two.c_str());
    JAGE_CHECK(none == two && none == "1 3 4 6 0 7 2 5 ");
}

// A host's hold stands the music's clock with its stems: a playlist entry does not run out and a crossfade does not end while nothing sounds.
JAGE_TEST(music, a_hosts_hold_stands_the_playlist_and_the_crossfade_with_the_stems) {
    a::Engine& e = fresh();
    a::Music& m = e.music();
    const a::TrackId first = track(e, "music.first", {stem("first")});
    const a::TrackId second = track(e, "music.second", {stem("second")});
    a::PlaylistDesc list;
    list.tracks = {first, second};
    list.crossfade = 0;
    list.entry_seconds = 1;
    m.play_playlist(list);
    wait_stem_start(e);
    JAGE_CHECK(m.current() == first);
    e.hold(a::HoldReason::Focus, true);
    wait(e, 3);
    const bool stood = m.current() == first;
    e.hold(a::HoldReason::Focus, false);
    wait(e, 0.5);
    const bool kept = m.current() == first;
    wait(e, 1);
    std::printf("playlist entry of 1 s: first after 3 s held %d, first 0.5 s after the release %d, second 1.5 s after it %d\n", stood ? 1 : 0, kept ? 1 : 0, m.current() == second ? 1 : 0);
    JAGE_CHECK(stood && kept && m.current() == second);
}

JAGE_TEST(music, play_track_starts_every_stem_synced) {
    a::Engine& e = fresh();
    a::Music& m = e.music();
    const a::TrackId t = track(e, "music.layers", {stem("bass"), stem("strings", false, 0.5f)});
    m.play(t, 0);
    wait_stem_start(e);
    JAGE_CHECK(m.current() == t);
    JAGE_CHECK(m.current_stems() == 2);
    JAGE_CHECK(m.stem_playing("bass") && m.stem_playing("strings"));  // every stem runs, audible or not
    JAGE_CHECK(m.stem_looping("bass"));                                 // stems loop so the track never falls apart
    JAGE_CHECK(near(m.stem_gain("bass"), 1, 0.001));
    JAGE_CHECK(near(m.stem_gain("strings"), 0, 0.001));                 // a stem that starts silent contributes no gain
    JAGE_CHECK(std::fabs(m.stem_time("strings") - m.stem_time("bass")) * 44100 <= 1024);  // stems are sample-synced
    JAGE_CHECK(m.stem_time("bass") > 0);
}

JAGE_TEST(music, play_track_crossfades_and_retires_the_old_track) {
    a::Engine& e = fresh();
    a::Music& m = e.music();
    const a::TrackId calm = track(e, "music.calm", {stem("calm")});
    const a::TrackId chase = track(e, "music.chase", {stem("chase")});
    m.play(calm, 0);
    wait_stem_start(e);
    JAGE_CHECK(m.current_stems() == 1);
    m.play(chase, 0.3f);
    JAGE_CHECK(m.current() == chase);  // the new track is current at once
    JAGE_CHECK(m.fading());
    wait(e, 0.15);
    JAGE_CHECK(m.active_stems() == 2);   // both tracks are alive during the crossfade
    JAGE_CHECK(m.stem_gain("chase") > 0);// the new track fades in
    wait(e, 0.4);
    JAGE_CHECK(!m.fading());
    JAGE_CHECK(m.active_stems() == 1);   // the old track is destroyed once its fade-out finished
    JAGE_CHECK(near(m.stem_gain("chase"), 1, 0.01));
}

JAGE_TEST(music, set_stem_audible_fades_a_layer_up_to_its_authored_volume) {
    a::Engine& e = fresh();
    a::Music& m = e.music();
    m.play(track(e, "music.horror", {stem("drone"), stem("dread", false, 0.6f)}), 0);
    wait_stem_start(e);
    JAGE_CHECK(near(m.stem_gain("dread"), 0, 0.001));
    m.set_stem_audible("dread", true, 0.2f);
    JAGE_CHECK(m.fading());
    wait(e, 0.06);
    JAGE_CHECK(m.stem_gain("dread") > 0);  // the layer is on its way up
    wait(e, 0.3);
    JAGE_CHECK(!m.fading());
    JAGE_CHECK(near(m.stem_gain("dread"), 0.6, 0.001));  // a faded-in layer lands on its authored volume
    JAGE_CHECK(near(m.stem_gain("drone"), 1, 0.001));    // the other layers are untouched
}

JAGE_TEST(music, bus_and_user_volumes_drive_the_stem_gain) {
    a::Engine& e = fresh();
    a::BusDesc master;
    master.id = "master";
    master.volume = 0.8f;
    (void)e.define_bus(master);
    a::BusDesc music;
    music.id = "music";
    music.volume = 0.5f;
    music.parent = "master";
    (void)e.define_bus(music);
    e.set_user_volume("music", 0.5f);
    e.music().play(track(e, "music.gain", {stem("theme")}, "music"), 0);
    e.frame(1.0 / 60);
    JAGE_CHECK(near(e.music().stem_gain("theme"), 0.2, 0.001));  // authored 0.8 * 0.5, user 0.5
}

JAGE_TEST(music, play_track_with_the_same_track_is_a_no_op) {
    a::Engine& e = fresh();
    a::Music& m = e.music();
    const a::TrackId t = track(e, "music.same", {stem("loop")});
    m.play(t, 0);
    wait_stem_start(e);
    const double before = m.stem_time("loop");
    m.play(t, 0.3f);
    JAGE_CHECK(!m.fading());  // replaying the current track starts no crossfade
    wait(e, 0.15);
    JAGE_CHECK(m.active_stems() == 1);           // no second copy was started
    JAGE_CHECK(m.stem_time("loop") != before);   // playback simply continued
    JAGE_CHECK(near(m.stem_gain("loop"), 1, 0.001));
}

JAGE_TEST(music, stats_and_bus_voices_count_active_music_stems) {
    a::Engine& e = fresh();
    a::BusDesc music_bus;
    music_bus.id = "music";
    music_bus.parent = "master";
    const a::BusId bid = e.define_bus(music_bus);
    a::Music& m = e.music();
    const a::TrackId two = track(e, "music.two", {stem("bass"), stem("strings", false, 0.5f)}, "music");
    const a::TrackId one = track(e, "music.one", {stem("lead")}, "music");

    m.play(two, 0);
    wait_stem_start(e);
    const a::Stats st2 = e.stats();
    const int bus2 = e.buses()[bid].voices;
    const jage::core::json::Value report = a::stats_json();
    const auto* report_music = report.find("music");
    int report_bus_voices = -1;
    if (const auto* buses = report.find("buses"); buses != nullptr && buses->type() == jage::core::json::Type::Array) {
        for (const auto& item : buses->as_array()) {
            const auto* id = item.find("id");
            const auto* v = item.find("voices");
            if (id != nullptr && id->type() == jage::core::json::Type::String && id->as_string() == "music" && v != nullptr)
                report_bus_voices = static_cast<int>(v->as_int());
        }
    }
    std::printf("    [two-stems] stats.music=%d stats.voices=%d bus.voices=%d json.music=%d json.bus.voices=%d\n",
                st2.music, st2.voices, bus2, report_music != nullptr ? static_cast<int>(report_music->as_int()) : -1, report_bus_voices);
    JAGE_CHECK(st2.music == 2 && st2.voices == 0 && bus2 == 2);
    JAGE_CHECK(report_music != nullptr && report_music->as_int() == 2 && report_bus_voices == 2);

    m.play(one, 0.3f);
    wait(e, 0.15);
    JAGE_CHECK(e.stats().music == 3 && e.buses()[bid].voices == 3);
    wait(e, 0.4);
    JAGE_CHECK(e.stats().music == 1 && e.buses()[bid].voices == 1);

    m.stop_immediate();
    JAGE_CHECK(e.stats().music == 0 && e.buses()[bid].voices == 0);
}
