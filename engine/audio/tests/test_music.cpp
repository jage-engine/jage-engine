// Adaptive music (manual chapter 30): bars, transitions, stingers, events and stems over a parameter, on rendered samples at computed frames.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "director.hpp"
#include "internal.hpp"

namespace a = jage::audio;

namespace {
constexpr std::uint64_t kLead = 2400;  // the schedule's 50 ms at 48 kHz

bool close(double x, double y, double tolerance) { return std::fabs(x - y) <= tolerance; }

// a clip that holds one level after another, each for its frames
struct Piece { float level; std::size_t frames; };
a::ClipRef pieces(std::initializer_list<Piece> list, std::uint32_t rate = 48000) {
    jage::assets::AudioClip c;
    c.sample_rate = rate;
    c.channels = 1;
    for (const Piece& p : list) c.samples.insert(c.samples.end(), p.frames, p.level);
    std::string error;
    a::ClipRef clip = a::make_clip(c, a::ClipFormat::Float32, "pieces", error);
    JAGE_CHECK(clip != nullptr);
    return clip;
}

a::Engine& started(std::uint32_t rate = 48000, const char* device = "offline") {
    a::Engine& e = a::engine();
    if (e.running()) e.stop();
    a::EngineDesc d;
    d.device = device;
    d.rate = rate;
    std::string error;
    JAGE_CHECK(e.start(d, error));
    e.reset();
    JAGE_CHECK(static_cast<std::uint64_t>(e.desc().schedule_lead * 48000) == kLead);
    return e;
}

// everything the master puts out from now on, by the mixer's frame; one channel, both are alike
struct Tap {
    a::Engine& e;
    std::uint64_t base;
    std::vector<float> samples;
    explicit Tap(a::Engine& engine) : e(engine), base(engine.mixer_frames()) {
        std::uint32_t rate = 0, channels = 0;
        std::string error;
        JAGE_CHECK(e.start_tap([this](std::span<const float> s) { for (std::size_t i = 0; i < s.size(); i += 2) samples.push_back(s[i]); }, rate, channels, error) && rate == 48000 && channels == 2);
    }
    ~Tap() { e.stop_tap(); }
    Tap(const Tap&) = delete;
    Tap& operator=(const Tap&) = delete;
    [[nodiscard]] double at(std::uint64_t frame) const { return frame >= base && frame - base < samples.size() ? static_cast<double>(samples[static_cast<std::size_t>(frame - base)]) : -1; }
    // the first frame from `from` on whose sample is not `level` any more
    [[nodiscard]] std::uint64_t leaves(double level, std::uint64_t from) const {
        while (frame_is(from, level)) ++from;
        return from;
    }
    [[nodiscard]] bool frame_is(std::uint64_t frame, double level) const { return frame - base < samples.size() && close(at(frame), level, 1e-4); }
};

void run(a::Engine& e, double seconds, double step = 1.0 / 60) {
    for (double t = 0; t < seconds; t += step) e.frame(step);
}

a::MusicTrackDesc track(const char* id, a::ClipRef clip, std::vector<a::TempoChange> tempo = {{1, 120, 4}}) {
    a::MusicTrackDesc t;
    t.id = id;
    t.stems = {a::Stem{std::move(clip), "all"}};
    t.tempo = std::move(tempo);
    return t;
}
constexpr std::size_t kBar = 96000, kBeat = 24000;  // at 120 beats per minute, 4 beats

// the mixer slot of the only track that plays
int music_slot(a::Engine& e) {
    for (std::size_t i = 0; i < e.impl().slots.size(); ++i) if (e.impl().slots[i].used && e.impl().slots[i].music) return static_cast<int>(i);
    return -1;
}

// An output the test steps block by block on its own thread, which can leave for another of its kind.
class StepDevice final : public a::Device {
public:
    StepDevice(a::RenderFn render, void* user, std::uint32_t rate) : render_(render), user_(user), rate_(rate) {}
    bool start(std::string&) override { block(); return true; }  // the open waits for a first callback
    void stop() noexcept override {}
    a::DeviceInfo info() const override {
        a::DeviceInfo i;
        i.backend = "step";
        i.name = "a stepped output";
        i.rate = rate_;
        i.channels = 2;
        i.period_frames = i.buffer_frames = 256;
        return i;
    }
    void block() {
        std::array<float, 512> out{};
        render_(user_, out.data(), 256, 2, 0);
        for (std::size_t i = 0; i < out.size(); i += 2) heard.push_back(out[i]);
    }
    void leave() { changed_.store(true, std::memory_order_release); }
    std::vector<float> heard;

private:
    a::RenderFn render_;
    void* user_;
    std::uint32_t rate_;
};
std::atomic<StepDevice*> g_step{nullptr};
std::atomic<std::uint32_t> g_step_rate{48000};
std::unique_ptr<a::Device> make_step(const a::DeviceDesc&, a::RenderFn render, void* user, std::string&) {
    auto d = std::make_unique<StepDevice>(render, user, g_step_rate.load());
    g_step.store(d.get());
    return d;
}
}  // namespace

JAGE_TEST(music_time, bars_beats_and_markers_are_seconds_of_the_clip) {
    // a pickup of 0.5 s, two bars of 4 beats at 120, then bars of 3 beats at 90: bars at 0.5, 2.5, 4.5, 6.5, 8.5, 10.5; the clip ends at 12.5
    a::MusicTrackDesc t = track("map", nullptr, {{1, 120, 4}, {3, 90, 3}});
    t.offset = 0.5;
    t.markers = {{"drop", 3, 2}, {"tail", 0, 1, 12}};
    std::string error;
    JAGE_CHECK(a::check_music_time(t, error));
    const double third = 60.0 / 90;
    JAGE_CHECK(close(a::music_seconds(t, 1), 0.5, 1e-9) && close(a::music_seconds(t, 2, 1.5), 2.75, 1e-9) && close(a::music_seconds(t, 3), 4.5, 1e-9) && close(a::music_seconds(t, 4, 3), 6.5 + 2 * third, 1e-9));
    const a::MusicBeat before = a::music_beat(t, 0.4), b = a::music_beat(t, 5.2), last = a::music_beat(t, 4.49);
    JAGE_CHECK(before.bar == 0 && b.bar == 3 && b.beat == 2 && close(b.seconds, 4.5 + third, 1e-9) && last.bar == 2 && last.beat == 4);
    const auto next = [&](a::MusicSync s, double from, const char* marker = "") { return a::music_next(t, s, marker, from, 12.5); };
    JAGE_CHECK(close(next(a::MusicSync::Bar, 0), 0.5, 1e-9) && close(next(a::MusicSync::Bar, 4.6), 6.5, 1e-9) && close(next(a::MusicSync::Bar, 6.5), 6.5, 1e-9));
    JAGE_CHECK(close(next(a::MusicSync::Beat, 4.6), 4.5 + third, 1e-9) && close(next(a::MusicSync::Beat, 4.3), 4.5, 1e-9));
    JAGE_CHECK(close(next(a::MusicSync::Bar, 11), 13, 1e-9) && close(next(a::MusicSync::Bar, 25.6), 27.5, 1e-9));  // over one loop, over two
    JAGE_CHECK(close(next(a::MusicSync::End, 3), 12.5, 1e-9) && close(next(a::MusicSync::End, 12.5), 12.5, 1e-9));
    JAGE_CHECK(close(next(a::MusicSync::Marker, 0, "drop"), 4.5 + third, 1e-9) && close(next(a::MusicSync::Marker, 6), 12, 1e-9) && close(next(a::MusicSync::Marker, 6, "drop"), 17 + third, 1e-9));
    JAGE_CHECK(std::isinf(next(a::MusicSync::Marker, 0, "none")) && std::isinf(a::music_next(track("plain", nullptr, {}), a::MusicSync::Bar, "", 0, 4)));
}

JAGE_TEST(music_time, a_track_document_keeps_its_bars_and_refuses_wrong_ones) {
    const std::uint64_t clip = a::add_clip_handle(pieces({{0.1f, 4800}}));
    const std::string stems = R"({"id": "doc", "stems": [{"id": "pad", "clip": "handle:)" + std::to_string(clip) + R"(", "volume_curve": {"parameter": "danger", "points": [[0, 0], [1, 1]]}}])";
    const auto read = [&](const std::string& rest, a::MusicTrackDesc& t, std::string& error) {
        jage::core::json::Value doc;
        jage::core::json::ParseError wrong;
        return jage::core::json::parse(stems + rest + "}", doc, wrong) && a::track_from_json(doc, "", {}, t, error);
    };
    a::MusicTrackDesc t;
    std::string error;
    JAGE_CHECK(read(R"(, "offset": 0.25, "tempo": [{"bar": 1, "bpm": 97.5, "beats": 3}, {"bar": 9, "bpm": 140}], "markers": [{"name": "drop", "bar": 9, "beat": 2.5}, {"name": "cry", "seconds": 3.5}])", t, error));
    const auto same = [](const a::MusicTrackDesc& x) {
        return x.offset == 0.25 && x.tempo.size() == 2 && x.tempo[0].bpm == 97.5 && x.tempo[0].beats == 3 && x.tempo[1].bar == 9 && x.tempo[1].beats == 4 && x.markers.size() == 2 && x.markers[0].bar == 9 &&
               x.markers[0].beat == 2.5 && x.markers[1].name == "cry" && x.markers[1].bar == 0 && x.markers[1].seconds == 3.5 && x.stems.size() == 1 && x.stems[0].volume_curve.parameter == "danger";
    };
    JAGE_CHECK(same(t));
    jage::core::json::Value written = a::track_to_json(t);
    written.set("stems", jage::core::json::Value(jage::core::json::Array{}));
    a::MusicTrackDesc again;
    JAGE_CHECK(a::track_from_json(written, "", {}, again, error) && again.tempo.size() == 2 && again.markers.size() == 2 && again.markers[0].beat == 2.5 && again.offset == 0.25);
    for (const char* wrong : {R"(, "tempo": [{"bar": 2, "bpm": 120}])", R"(, "tempo": [{"bar": 1, "bpm": 0}])", R"(, "tempo": [{"bar": 1, "bpm": 120, "beats": 0}])",
                              R"(, "tempo": [{"bar": 1, "bpm": 120}, {"bar": 1, "bpm": 90}])", R"(, "markers": [{"name": "drop", "bar": 2}])", R"(, "markers": [{"seconds": 2}])", R"(, "offset": -1)"}) {
        error.clear();
        const bool refused = !read(wrong, t, error);
        if (!refused || error.empty()) std::printf("    taken: %s\n", wrong);
        JAGE_CHECK(refused && !error.empty());
    }
    a::release_clip_handle(clip);
}

// Acceptance: a transition falls on the next beat, bar, marker or loop end to the sample, whatever the game's frame time and the clip's rate.
JAGE_TEST(adaptive_music, a_transition_falls_on_its_place_to_the_sample) {
    struct Case { const char* what; a::MusicSync sync; std::uint32_t rate; double step; std::uint64_t place; std::vector<a::TempoChange> tempo; };
    const std::vector<Case> cases = {
        {"next bar", a::MusicSync::Bar, 48000, 1.0 / 60, kBar, {{1, 120, 4}}},
        {"next bar, 23 ms frames", a::MusicSync::Bar, 48000, 0.023, kBar, {{1, 120, 4}}},
        {"next bar of a 44.1 kHz clip", a::MusicSync::Bar, 44100, 1.0 / 60, kBar, {{1, 120, 4}}},
        {"next beat", a::MusicSync::Beat, 48000, 1.0 / 60, 2 * kBeat, {{1, 120, 4}}},
        {"a marker between two beats", a::MusicSync::Marker, 48000, 1.0 / 60, 84000, {{1, 120, 4}}},
        {"the loop's end", a::MusicSync::End, 48000, 1.0 / 60, 192000, {{1, 120, 4}}},
        {"a bar after the tempo changed", a::MusicSync::Bar, 48000, 1.0 / 60, 57600, {{1, 200, 1}, {3, 100, 1}}},  // bars of 14400, then of 28800 frames
    };
    for (const Case& c : cases) {
        a::Engine& e = started();
        const Tap tap(e);
        a::MusicTrackDesc from = track("from", pieces({{0.25f, std::size_t{4} * c.rate}}, c.rate), c.tempo);
        from.markers = {{"turn", 1, 4.5}};
        if (c.sync != a::MusicSync::Marker) from.markers.clear();
        const a::TrackId first = e.define_track(from), second = e.define_track(track("to", pieces({{0.5f, 48000}})));
        a::Music& m = e.music();
        const std::uint64_t origin = e.mixer_frames() + kLead;
        m.play(first, 0);
        run(e, 0.7, c.step);
        JAGE_CHECK(m.transition(second, {c.sync, c.sync == a::MusicSync::Marker ? "turn" : ""}));
        const a::MusicState waits = m.state();
        JAGE_CHECK(waits.transition && waits.track == first && waits.next == second && close(waits.until, static_cast<double>(origin + c.place - e.mixer_frames()) / 48000, 1e-3));
        run(e, 4.5, c.step);
        const std::uint64_t expected = origin + c.place, got = tap.leaves(0.25, origin + 2000);
        std::printf("    %s: at frame %llu, computed %llu\n", c.what, static_cast<unsigned long long>(got), static_cast<unsigned long long>(expected));
        JAGE_CHECK(got + 1 >= expected && got <= expected + 1);
        JAGE_CHECK(close(tap.at(got), 0.75, 1e-3));                    // both on that frame: the new one is there at once
        JAGE_CHECK(tap.leaves(0.5, got + a::kStopFade) > got + 48000);  // and alone after the old one's last 128 frames
        JAGE_CHECK(m.current() == second && !m.state().transition && m.active_stems() == 1);
    }
    a::engine().stop();
}

JAGE_TEST(adaptive_music, a_pickup_sounds_before_the_bar_it_leads_to) {
    a::Engine& e = started();
    a::MusicTrackDesc to = track("to", pieces({{0.125f, 4800}, {0.5f, 91200}}));
    to.offset = 0.1;
    const a::TrackId from = e.define_track(track("from", pieces({{0.25f, 2 * kBar}}))), next = e.define_track(to);
    a::Music& m = e.music();
    // asked for in time; and when the pickup no longer fits before the bar, which takes the bar after it
    for (const bool late : {false, true}) {
        m.stop_immediate();
        run(e, 0.1);
        const Tap tap(e);
        const std::uint64_t origin = e.mixer_frames() + kLead, bar = origin + (late ? 2 : 1) * kBar;
        m.play(from, 0);
        while (e.mixer_frames() < origin + (late ? kBar - 6000 : kBeat)) e.frame(1.0 / 60);
        JAGE_CHECK(m.transition(next));
        run(e, 2.5);
        JAGE_CHECK(tap.leaves(0.25, origin + 2000) == bar - 4800);
        JAGE_CHECK(tap.leaves(0.375, bar - 4800) == bar && close(tap.at(bar), 0.75, 1e-3) && tap.frame_is(bar + a::kStopFade, 0.5));
    }
    e.stop();
}

JAGE_TEST(adaptive_music, a_pause_moves_a_waiting_transition_with_its_bar) {
    a::Engine& e = started();
    const Tap tap(e);
    const a::TrackId from = e.define_track(track("from", pieces({{0.25f, 2 * kBar}}))), to = e.define_track(track("to", pieces({{0.5f, kBar}})));
    a::Music& m = e.music();
    const std::uint64_t bar = e.mixer_frames() + kLead + kBar;
    m.play(from, 0);
    run(e, 0.5);
    JAGE_CHECK(m.transition(to));
    const std::uint64_t held_from = e.mixer_frames();
    e.set_paused(true);
    run(e, 3);  // far past the bar
    e.set_paused(false);
    const std::uint64_t held_to = e.mixer_frames();
    JAGE_CHECK(m.current() == from && m.state().transition && tap.frame_is(held_to - 100, 0));
    run(e, 2.5);
    const std::uint64_t got = tap.leaves(0.25, held_to + 600);
    const std::uint64_t expected = bar + held_to - held_from - a::kStopFade;  // the music plays on while the pause fades it
    std::printf("    at frame %llu, the bar at %llu after a pause of %llu\n", static_cast<unsigned long long>(got), static_cast<unsigned long long>(expected), static_cast<unsigned long long>(held_to - held_from));
    JAGE_CHECK(got == expected && m.current() == to);
    e.stop();
}

JAGE_TEST(adaptive_music, a_transitions_fades_are_equal_power_from_the_bar) {
    a::Engine& e = started();
    const Tap tap(e);
    const a::TrackId from = e.define_track(track("from", pieces({{0.25f, 2 * kBar}}))), to = e.define_track(track("to", pieces({{0.5f, kBar}})));
    const std::uint64_t bar = e.mixer_frames() + kLead + kBar;
    e.music().play(from, 0);
    run(e, 0.5);
    JAGE_CHECK(e.music().transition(to, {a::MusicSync::Bar, "", 0.5f, 0.25f}));
    run(e, 3);
    double worst = 0;
    for (std::uint64_t k = 0; k < 30000; k += 7) {
        const double half = std::acos(0.0), out = k < 24000 ? std::cos(half * static_cast<double>(k) / 24000) : 0, in = k < 12000 ? std::sin(half * static_cast<double>(k) / 12000) : 1;
        worst = std::max(worst, std::fabs(tap.at(bar + k) - (0.25 * out + 0.5 * in)));
    }
    std::printf("    largest difference from the computed fades %.6f\n", worst);
    JAGE_CHECK(worst < 1e-3 && !e.music().fading() && e.music().active_stems() == 1);
    e.stop();
}

JAGE_TEST(adaptive_music, a_later_transition_or_none_takes_the_place_of_one_that_waits) {
    a::Engine& e = started();
    const Tap tap(e);
    a::Music& m = e.music();
    const a::TrackId from = e.define_track(track("from", pieces({{0.25f, 2 * kBar}}))), loud = e.define_track(track("loud", pieces({{0.6f, kBar}}))), to = e.define_track(track("to", pieces({{0.5f, kBar}})));
    const std::uint64_t origin = e.mixer_frames() + kLead;
    m.play(from, 0);
    run(e, 0.7);
    JAGE_CHECK(m.transition(loud) && m.active_stems() == 2 && !m.fading());
    m.cancel_transition();
    JAGE_CHECK(!m.state().transition && m.active_stems() == 1);
    run(e, 2);  // past the bar
    JAGE_CHECK(tap.leaves(0.25, origin + 2000) >= origin + kBar + kBeat / 2 && m.current() == from);
    JAGE_CHECK(m.transition(loud, {a::MusicSync::Bar}) && m.transition(to, {a::MusicSync::Beat}));
    const std::uint64_t beat = origin + (e.mixer_frames() + kLead - origin + kBeat - 1) / kBeat * kBeat;
    run(e, 2);
    JAGE_CHECK(tap.leaves(0.25, origin + 2000) == beat && m.current() == to);
    bool never = true;
    for (std::uint64_t f = beat + a::kStopFade; f < e.mixer_frames(); ++f) never = never && tap.frame_is(f, 0.5);
    JAGE_CHECK(never);
    // to silence, on the bar; an unknown track changes nothing
    JAGE_CHECK(!m.transition(99) && m.transition(0, {a::MusicSync::Bar}));
    run(e, 2.5);
    JAGE_CHECK(m.current() == 0 && m.active_stems() == 0 && tap.frame_is(e.mixer_frames() - 1, 0));
    e.stop();
}

// Acceptance: a stinger plays over the stem on a marker's callback, on the marker's very frame. The events: every beat once, over the loop.
JAGE_TEST(adaptive_music, a_stinger_from_a_markers_callback_sounds_on_the_marker) {
    a::Engine& e = started();
    const Tap tap(e);
    a::MusicTrackDesc t = track("theme", pieces({{0.25f, 2 * kBar}}));
    t.markers = {{"hit", 2, 2.5}};
    const std::uint64_t origin = e.mixer_frames() + kLead, marker = origin + kBar + kBeat + kBeat / 2;
    const a::ClipRef hit = pieces({{0.375f, 9600}});
    a::Music& m = e.music();
    std::vector<a::MusicEvent> events;
    m.on_event([&](const a::MusicEvent& event) {
        events.push_back(event);
        if (event.kind == a::MusicEventKind::Marker && event.frame < marker + kBar) JAGE_CHECK(m.stinger({hit, "", 1, a::MusicSync::Now, "", event.frame}));
    });
    m.play(e.define_track(t), 0);
    run(e, 5);
    const std::uint64_t got = tap.leaves(0.25, origin + 2000);
    std::printf("    the stinger at frame %llu, the marker at %llu\n", static_cast<unsigned long long>(got), static_cast<unsigned long long>(marker));
    JAGE_CHECK(got == marker && tap.leaves(0.625, marker) == marker + 9600 && tap.frame_is(marker + 9600, 0.25));
    std::uint64_t beats = 0, markers = 0, tracks = 0;
    bool placed = true, ahead = true;
    for (const a::MusicEvent& event : events) {
        if (event.frame != origin) ahead = ahead && event.ahead > 0.05 && event.ahead <= 0.1 + 1e-9;  // the first begins a lead after its play
        if (event.kind == a::MusicEventKind::Track) { ++tracks; placed = placed && event.frame == origin; }
        if (event.kind == a::MusicEventKind::Marker) { ++markers; placed = placed && event.marker == "hit" && event.bar == 2 && event.beat == 2; }
        if (event.kind != a::MusicEventKind::Beat) continue;
        placed = placed && event.frame == origin + beats * kBeat && event.bar == static_cast<int>(beats / 4 % 2) + 1 && event.beat == static_cast<int>(beats % 4) + 1;
        ++beats;
    }
    std::printf("    %llu beats, %llu markers, %llu tracks\n", static_cast<unsigned long long>(beats), static_cast<unsigned long long>(markers), static_cast<unsigned long long>(tracks));
    JAGE_CHECK(placed && ahead && tracks == 1 && markers == 1 && beats == (e.mixer_frames() + 2 * kLead - origin + kBeat - 1) / kBeat);
    e.stop();
}

JAGE_TEST(adaptive_music, a_stinger_waits_for_its_beat_and_the_queue_keeps_the_events) {
    a::Engine& e = started();
    const Tap tap(e);
    a::Music& m = e.music();
    const a::ClipRef hit = pieces({{0.375f, 4800}});
    const std::uint64_t origin = e.mixer_frames() + kLead;
    m.queue_events(true);
    m.play(e.define_track(track("theme", pieces({{0.25f, 2 * kBar}}))), 0);
    run(e, 0.7);
    JAGE_CHECK(m.stinger({hit, "", 1, a::MusicSync::Beat}) && !m.stinger({}));
    run(e, 1);
    JAGE_CHECK(tap.leaves(0.25, origin + 2000) == origin + 2 * kBeat);
    const std::vector<a::MusicEvent> events = m.take_events();
    JAGE_CHECK(events.size() == 5 && events[0].kind == a::MusicEventKind::Track && events[4].bar == 1 && events[4].beat == 4 && m.take_events().empty());
    // one that waits goes with the music it waited for
    JAGE_CHECK(m.stinger({hit, "", 1, a::MusicSync::Bar}));
    m.stop(0);
    run(e, 1.5);
    JAGE_CHECK(tap.frame_is(e.mixer_frames() - 1, 0) && tap.leaves(0, e.mixer_frames() - 60000) >= e.mixer_frames());
    e.stop();
}

// Acceptance: a stem over a parameter follows the curve in a recorded run.
JAGE_TEST(adaptive_music, a_stem_fades_by_its_curve_over_a_parameter) {
    a::Engine& e = started();
    const Tap tap(e);
    a::ParameterDesc danger;
    danger.name = "danger";
    danger.max = 1;
    const a::ParamId id = e.define_parameter(danger);
    a::MusicTrackDesc t = track("theme", pieces({{0.5f, 2 * kBar}}));
    t.stems[0].volume_curve = {"danger", {{0, 0}, {0.5f, 0.1f}, {1, 1}}};
    e.music().play(e.define_track(t), 0);
    run(e, 0.3);
    JAGE_CHECK(tap.frame_is(e.mixer_frames() - 1, 0) && e.music().stem_gain("all") == 0);
    e.trace_parameters(true);
    JAGE_CHECK(e.set_parameter("danger", 1, 1));
    run(e, 1.2);
    const std::vector<a::Engine::ParameterBlock> blocks = e.take_parameter_trace();
    double worst = 0, between = 0;
    std::size_t counted = 0;
    for (const a::Engine::ParameterBlock& b : blocks) {
        if (b.frame + b.frames >= e.mixer_frames()) continue;
        const double x = static_cast<double>(b.values[id]), y = x < 0.5 ? 0.2 * x : 0.1 + 1.8 * (x - 0.5);
        worst = std::max(worst, std::fabs(tap.at(b.frame + b.frames) - 0.5 * y));
        between += x > 0.1 && x < 0.9 ? 1 : 0;
        ++counted;
    }
    std::printf("    %zu blocks, %.0f of them between 0.1 and 0.9, largest difference from the curve %.6f\n", counted, between, worst);
    JAGE_CHECK(between > 20 && worst < 1e-3 && tap.frame_is(e.mixer_frames() - 1, 0.5) && close(static_cast<double>(e.music().stem_gain("all")), 1, 1e-6));
    e.trace_parameters(false);
    e.stop();
}

// Bug: a stem that got its voice after the others began a schedule's lead behind them.
JAGE_TEST(adaptive_music, a_stem_that_starts_late_runs_with_the_others) {
    a::Engine& e = started();
    e.set_max_voices(400);
    e.set_real_voices(400);
    jage::assets::AudioClip ramp;
    ramp.sample_rate = 48000;
    ramp.channels = 1;
    for (std::size_t i = 0; i < 480000; ++i) ramp.samples.push_back(static_cast<float>(i) / 1920000);
    std::string error;
    const a::ClipRef clip = a::make_clip(ramp, a::ClipFormat::Float32, "ramp", error), quiet = pieces({{0, 48000}});
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.loop = true;
    for (std::uint32_t i = 0; i + 1 < a::kMaxSlots; ++i) (void)e.play(quiet, params);
    run(e, 0.05);
    JAGE_CHECK(e.stats().real == static_cast<int>(a::kMaxSlots) - 1);
    a::MusicTrackDesc t = track("theme", clip);
    t.stems.push_back(a::Stem{clip, "late"});
    const Tap tap(e);
    const std::uint64_t origin = e.mixer_frames() + kLead;
    e.music().play(e.define_track(t), 0);
    run(e, 0.5);
    JAGE_CHECK(e.music().stem_playing("all") && !e.music().stem_playing("late"));
    e.stop_all();
    run(e, 0.7);
    JAGE_CHECK(e.music().stem_playing("late"));
    const std::uint64_t f = e.mixer_frames() - 1;
    const double lag = (2 * static_cast<double>(f - origin) / 1920000 - tap.at(f)) * 1920000;
    std::printf("    the late stem %.2f frames behind\n", lag);
    JAGE_CHECK(std::fabs(lag) < 1.5);
    e.stop();
}

// Bug: a beat a fraction of a frame before the last update's end was never told. At 142 beats a minute and 44.1 kHz that is the one at 6.8 s.
JAGE_TEST(adaptive_music, every_beat_of_an_uneven_tempo_comes_once_at_44100) {
    a::Engine& e = started(44100);
    a::Music& m = e.music();
    std::vector<a::MusicEvent> beats;
    m.on_event([&](const a::MusicEvent& event) { if (event.kind == a::MusicEventKind::Beat) beats.push_back(event); });
    const std::uint64_t lead = static_cast<std::uint64_t>(e.desc().schedule_lead * 44100), origin = e.mixer_frames() + lead;
    m.play(e.define_track(track("uneven", pieces({{0.25f, std::size_t{44100} * 20}}, 44100), {{1, 142, 4}})), 0);
    for (int i = 0; i < 1000; ++i) e.frame(512.0 / 44100);
    std::size_t expected = 0;
    bool placed = true;
    for (;; ++expected) {
        const std::uint64_t frame = static_cast<std::uint64_t>(std::llround(static_cast<double>(origin) + static_cast<double>(expected) * 60 / 142 * 44100));
        if (frame >= e.mixer_frames() + 2 * lead) break;
        placed = placed && expected < beats.size() && beats[expected].frame == frame && beats[expected].bar == static_cast<int>(expected / 4) + 1 && beats[expected].beat == static_cast<int>(expected % 4) + 1;
    }
    std::printf("    %zu beats told, %zu computed\n", beats.size(), expected);
    JAGE_CHECK(placed && beats.size() == expected && expected > 25);
    e.stop();
}

// Bug: when one long frame ran over a change, the last beats and markers of the old track were never told.
JAGE_TEST(adaptive_music, a_long_frame_over_a_change_tells_the_old_tracks_last_places) {
    a::Engine& e = started();
    a::Music& m = e.music();
    a::MusicTrackDesc from = track("from", pieces({{0.25f, 2 * kBar}}));
    from.markers = {{"last", 1, 4.5}};
    const a::TrackId first = e.define_track(from), second = e.define_track(track("to", pieces({{0.5f, kBar}})));
    const std::uint64_t origin = e.mixer_frames() + kLead;
    m.queue_events(true);
    m.play(first, 0);
    run(e, 1.6);
    JAGE_CHECK(m.transition(second) && m.take_events().size() == 5);  // the track and its four beats
    e.frame(0.6);
    const std::vector<a::MusicEvent> events = m.take_events();
    for (const a::MusicEvent& event : events) std::printf("    kind %d of track %u at frame %llu, %.3f s ahead\n", static_cast<int>(event.kind), event.track, static_cast<unsigned long long>(event.frame - origin), event.ahead);
    JAGE_CHECK(events.size() == 3 && m.current() == second);
    if (events.size() == 3) {
        JAGE_CHECK(events[0].kind == a::MusicEventKind::Marker && events[0].track == first && events[0].frame == origin + 84000 && events[0].ahead < 0);
        JAGE_CHECK(events[1].kind == a::MusicEventKind::Track && events[1].track == second && events[1].frame == origin + kBar);
        JAGE_CHECK(events[2].kind == a::MusicEventKind::Beat && events[2].track == second && events[2].frame == origin + kBar);
    }
    e.stop();
}

// Bug: a track that fell behind (its stream starved) lost the bar its change was placed on, and the beats told before were told again.
JAGE_TEST(adaptive_music, a_change_moves_with_a_track_that_fell_behind) {
    a::Engine& e = started();
    const Tap tap(e);
    a::Music& m = e.music();
    std::vector<a::MusicEvent> beats;
    const a::TrackId from = e.define_track(track("from", pieces({{0.25f, kBar}, {0.3125f, kBar}}))), to = e.define_track(track("to", pieces({{0.5f, kBar}})));
    m.on_event([&](const a::MusicEvent& event) { if (event.kind == a::MusicEventKind::Beat && event.track == from) beats.push_back(event); });
    const std::uint64_t origin = e.mixer_frames() + kLead;
    m.play(from, 0);
    run(e, 0.5);
    const int slot = music_slot(e);
    JAGE_CHECK(slot >= 0 && beats.size() == 2);
    if (slot < 0) return;
    JAGE_CHECK(m.transition(to));
    // 0.1 s lost, as a stream that starved loses it
    a::Mixer& mixer = *e.impl().mixer;
    mixer.place_for_test(static_cast<std::uint32_t>(slot), mixer.fb[static_cast<std::size_t>(slot)].absolute_frame.load() - 4800);
    run(e, 3);
    const std::uint64_t got = tap.leaves(0.25, origin + 2000);
    std::printf("    the change at frame %llu, the bar at %llu\n", static_cast<unsigned long long>(got), static_cast<unsigned long long>(origin + kBar + 4800));
    JAGE_CHECK(got == origin + kBar + 4800 && close(tap.at(got), 0.8125, 1e-3) && tap.leaves(0.5, got + a::kStopFade) > got + kBar / 2 && m.current() == to);
    JAGE_CHECK(beats.size() == 4 && beats[1].frame == origin + kBeat && beats[2].frame == origin + 2 * kBeat + 4800 && beats[3].frame == origin + 3 * kBeat + 4800);
    e.stop();
}

// Bug: a change taken back while the command ring was full let the old track fade out on the bar.
JAGE_TEST(adaptive_music, a_change_taken_back_into_a_full_ring_leaves_the_track_playing) {
    a::Engine& e = started();
    const Tap tap(e);
    a::Music& m = e.music();
    const std::uint64_t origin = e.mixer_frames() + kLead;
    m.play(e.define_track(track("from", pieces({{0.25f, 2 * kBar}}))), 0);
    run(e, 0.7);
    JAGE_CHECK(m.transition(e.define_track(track("loud", pieces({{0.6f, kBar}})))));
    a::Command nobodys;  // of a voice that never was
    nobodys.slot = static_cast<std::uint16_t>(a::kMaxSlots - 1);
    nobodys.generation = 0xFFFFFFFFu;
    nobodys.params = a::VoiceParams{};
    while (e.impl().mixer->commands.push(nobodys)) {}
    m.cancel_transition();
    run(e, 3);
    JAGE_CHECK(tap.leaves(0.25, origin + 2000) >= e.mixer_frames() && m.active_stems() == 1);
    e.stop();
}

// Bug: a track whose output went began again at 0 when it found every mixer slot taken at first.
JAGE_TEST(adaptive_music, a_lifted_track_that_waits_for_a_slot_goes_on_at_its_place) {
    a::Engine& e = started();
    e.set_max_voices(400);
    e.set_real_voices(400);
    const a::ClipRef quiet = pieces({{0, 48000}});
    a::PlaybackParams params;
    params.spatial = a::SpatialMode::TwoD;
    params.loop = true;
    for (std::uint32_t i = 0; i + 1 < a::kMaxSlots; ++i) (void)e.play(quiet, params);
    run(e, 0.05);
    const Tap tap(e);
    a::Music& m = e.music();
    m.play(e.define_track(track("theme", pieces({{0.25f, 48000}, {0.3125f, 432000}}))), 0);
    run(e, 1.3);
    const int slot = music_slot(e);
    JAGE_CHECK(slot >= 0 && tap.frame_is(e.mixer_frames() - 1, 0.3125));
    m.lift();  // its voice sounds on and keeps the last slot
    run(e, 0.2);
    JAGE_CHECK(!m.stem_playing("all"));
    e.impl().stop_slot(slot);
    run(e, 0.2);
    JAGE_CHECK(m.stem_playing("all") && tap.frame_is(e.mixer_frames() - 1, 0.3125));
    e.stop();
}

// Bug: an event kept over a change of the output named a frame of the old clock, and the beats told before the change were told again. The
// change that waits falls on its bar on the new output, here of another rate.
JAGE_TEST(adaptive_music, a_waiting_change_and_an_events_frame_go_over_to_another_output) {
    a::register_device_backend("step", &make_step, false);
    g_step_rate.store(48000);
    a::Engine& e = started(48000, "step");
    a::Music& m = e.music();
    std::vector<a::MusicEvent> events;
    m.on_event([&](const a::MusicEvent& event) { events.push_back(event); });
    const a::TrackId from = e.define_track(track("from", pieces({{0.25f, kBar}, {0.3125f, kBar}}))), to = e.define_track(track("to", pieces({{0.5f, kBar}})));
    m.play(from, 0);
    for (int i = 0; i < 844; ++i) { g_step.load()->block(); e.frame(256.0 / 48000); }  // 4.5 s: into the second loop
    JAGE_CHECK(m.transition(to) && events.size() > 9);
    if (events.empty()) return;
    const std::uint64_t kept = events.back().frame;
    g_step_rate.store(44100);
    g_step.load()->leave();
    const jage::test::HangDeadline hang;
    while (hang.open() && e.device_info().rate != 44100) { e.frame(1.0 / 1000); jage::platform::sleep_ns(100'000); }
    JAGE_CHECK(e.device_info().rate == 44100 && m.state().transition && m.stinger({pieces({{0.125f, 4800}}), "", 1, a::MusicSync::Now, "", kept}));
    StepDevice& now = *g_step.load();
    for (int i = 0; i < 400; ++i) { now.block(); e.frame(256.0 / 44100); }
    const std::vector<float>& heard = now.heard;
    const auto first = [&](double level) { return static_cast<std::size_t>(std::find_if(heard.begin(), heard.end(), [&](float s) { return static_cast<double>(s) > level; }) - heard.begin()); };
    const std::size_t stung = first(0.36), changed = first(0.6);
    std::printf("    the stinger after %zu frames, the change after %zu of %zu\n", stung, changed, heard.size());
    JAGE_CHECK(stung < 8820 && changed > 44100 && changed + 4 < heard.size() && m.current() == to);
    if (changed > 4 && changed + 4 < heard.size()) JAGE_CHECK(close(static_cast<double>(heard[changed - 4]), 0.25, 5e-3) && close(static_cast<double>(heard[changed + 4]), 0.8125, 5e-3));
    int beats = 0, tracks = 0;
    bool in_order = true;
    for (const a::MusicEvent& event : events) {
        tracks += event.kind == a::MusicEventKind::Track ? 1 : 0;
        if (event.kind != a::MusicEventKind::Beat || event.track != from) continue;
        in_order = in_order && (event.bar - 1) * 4 + event.beat - 1 == beats % 8;
        ++beats;
    }
    JAGE_CHECK(in_order && beats == 12 && tracks == 2);
    e.stop();
}

// A streamed track: the change falls where the samples pass the bar.
JAGE_TEST(adaptive_music, a_streamed_tracks_change_falls_on_its_bar) {
    const jage::test::TempDir dir("audio-music-stream");
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.assign(kBar, 0.25f);
    c.samples.insert(c.samples.end(), kBar, 0.3125f);
    const std::string file = dir.child("bars.wav");
    JAGE_CHECK(jage::platform::write_file(file, jage::assets::encode_wav(c)));
    a::ClipPolicy policy;
    policy.stream_seconds = 0.05;
    std::string error;
    const a::ClipRef streamed = a::load_runtime_clip_file(file, policy, error);
    JAGE_CHECK(streamed != nullptr && streamed->info.streamed());
    const auto paced = [](a::Engine& e, double seconds) { for (double t = 0; t < seconds; t += 1.0 / 60) { e.frame(1.0 / 60); jage::platform::sleep_ns(2'000'000); } };
    bool starved = true;
    for (int round = 0; round < 5; ++round) {  // a stream that starves right before the change cannot move it any more
        a::Engine& e = started();
        const Tap tap(e);
        a::Music& m = e.music();
        const std::uint64_t begin = e.mixer_frames();
        const a::TrackId to = e.define_track(track("to", pieces({{0.5f, kBar}})));
        m.play(e.define_track(track("from", streamed)), 0);
        paced(e, 0.5);
        const std::uint64_t before = e.stats().stream_underruns;
        JAGE_CHECK(m.transition(to));
        paced(e, 2.5);
        starved = e.stats().stream_underruns != before;
        if (starved) continue;
        std::uint64_t got = begin;
        while (got < e.mixer_frames() && tap.at(got) < 0.6) ++got;
        std::printf("    the change at frame %llu, round %d\n", static_cast<unsigned long long>(got - begin), round);
        JAGE_CHECK(got < e.mixer_frames() && close(tap.at(got - 1), 0.25, 1e-3) && close(tap.at(got), 0.8125, 1e-3) && m.current() == to);
        break;
    }
    JAGE_CHECK(!starved);
    a::engine().stop();
}

// `jage audio music` on a project: the change lies on the bar in the file it captured, a wrong argument is refused.
JAGE_TEST(adaptive_music, the_command_plays_a_projects_track_and_changes_it_on_the_bar) {
    const jage::test::TempDir dir("audio-music");
    const std::string root = jage::platform::join(dir.path(), "game"), captured = jage::platform::join(dir.path(), "out.wav");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Music", error));
    const auto write = [&](const char* id, float level) {
        jage::assets::AudioClip c;
        c.sample_rate = 48000;
        c.channels = 1;
        c.samples.assign(2 * kBar, level);
        const std::string at = jage::platform::join(jage::platform::join(root, "assets"), id);
        JAGE_CHECK(jage::platform::write_file(at + ".wav", jage::assets::encode_wav(c)));
        JAGE_CHECK(jage::platform::write_text(at + ".music.json", std::string(R"({"id": ")") + id + R"(", "tempo": [{"bar": 1, "bpm": 120}], "stems": [{"id": "all", "clip": ")" + id + R"(.wav"}]})"));
    };
    write("calm", 0.2f);
    write("fight", 0.4f);
    const jage::core::Command* const audio = jage::core::find_command("audio");
    JAGE_CHECK(audio != nullptr);
    if (audio == nullptr) return;
    const std::vector<std::string_view> play = {"music", root, "calm", "--to", "fight", "--seconds", "3", "--device", "offline", "--rate", "48000", "--capture", captured};
    JAGE_CHECK(audio->fn(play) == 0);
    std::vector<std::uint8_t> bytes;
    jage::assets::AudioClip out;
    JAGE_CHECK(jage::platform::read_file(captured, bytes) && jage::assets::decode_wav(bytes, out, error) && out.channels == 2 && out.samples.size() > 280000);
    std::size_t f = kLead + 2000;
    while (f * 2 < out.samples.size() && out.samples[f * 2] < 0.2002f) ++f;  // a project's clip is ADPCM, whose first samples climb to a level
    std::printf("    the change at frame %zu, the bar at %zu\n", f, static_cast<std::size_t>(kLead) + kBar);
    JAGE_CHECK(f + 1 >= kLead + kBar && f <= kLead + kBar + 1 && close(static_cast<double>(out.samples[(f + 10) * 2]), 0.6, 0.02) && close(static_cast<double>(out.samples[out.samples.size() - 200]), 0.4, 0.01));
    JAGE_CHECK(audio->fn(std::vector<std::string_view>{"music", root, "none", "--device", "offline"}) == 1);
    JAGE_CHECK(audio->fn(std::vector<std::string_view>{"music", root, "calm", "--sync", "soon"}) == 2);
}

JAGE_TEST(adaptive_music, the_mixer_allocates_nothing_in_a_fade_and_a_start_on_the_musics_clock) {
    const a::ClipRef clip = pieces({{0.25f, 48000}});
    const auto mixer = std::make_unique<a::Mixer>(48000, 2);
    const auto send = [&](a::CommandType type, std::uint16_t slot, std::uint64_t at) {
        a::Command c;
        c.type = type;
        c.slot = slot;
        c.generation = 1;
        c.at = at;
        if (type == a::CommandType::Start) {
            c.start = a::StartCommand{};
            c.start.clip = clip.get();
            c.start.loop = c.start.pausable = c.start.music = true;
            c.start.parts = 1;
            c.start.volume = c.start.pitch = a::VoiceCurve::none();
        } else if (type == a::CommandType::Params) {
            c.params = a::VoiceParams{};
            c.params.gains[0][0] = c.params.gains[0][1] = 1;
            c.params.step = 1;
            c.params.shadow_hz[0] = c.params.shadow_hz[1] = 20000;
        } else {
            c.fade = a::FadeCommand{slot == 0 ? -1.0f : 0.0f, slot == 0 ? 0.0f : 1.0f, 4800, false};
        }
        JAGE_CHECK(mixer->commands.push(c));
    };
    for (std::uint16_t slot = 0; slot < 2; ++slot) {
        send(a::CommandType::Start, slot, slot == 0 ? 0 : 1000);
        send(a::CommandType::Params, slot, 0);
        send(a::CommandType::Fade, slot, 1000);
    }
    std::vector<float> out(std::size_t{512} * 2);
    jage::test_alloc::start();
    for (int i = 0; i < 20; ++i) mixer->render(out.data(), 512, 0);
    const std::uint64_t allocations = jage::test_alloc::stop().thread_count;
    std::printf("    %llu allocations in 20 blocks\n", static_cast<unsigned long long>(allocations));
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
    else std::printf("    %s: the allocation assertion skipped\n", jage::test_alloc::not_counted());
    JAGE_CHECK(close(static_cast<double>(out[0]), 0.25, 1e-6) && mixer->ran.load() == 20 * 512);
}
