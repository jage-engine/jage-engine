// `jage audio`: devices, latency, playing a file or a tone, stats; and the audio test-scene probes.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "director.hpp"
#include "jage/audio/voice.hpp"
#include "effect_commands.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/core/command_part.hpp"
#include "audio_cli.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/timing.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/text/localization.hpp"

namespace jage::audio {
namespace command_detail {
using core::json::Value;

std::string arg(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
double num(std::span<const std::string_view> args, std::string_view name, double fallback) {
    const std::string v = arg(args, name);
    return v.empty() ? fallback : std::atof(v.c_str());
}

assets::AudioClip tone(double hz, double seconds, std::uint32_t rate, float amplitude, bool click) {
    assets::AudioClip c;
    c.sample_rate = rate;
    c.channels = 1;
    c.samples.resize(static_cast<std::size_t>(seconds * rate));
    for (std::size_t i = 0; i < c.samples.size(); ++i)
        c.samples[i] = click ? (i < 48 ? amplitude : 0.0f) : amplitude * static_cast<float>(std::sin(2 * 3.14159265358979 * hz * static_cast<double>(i) / rate));
    return c;
}

void print(const Value& v) { std::fputs(core::json::write(v).c_str(), stdout); }

bool start(std::span<const std::string_view> args, std::string_view fallback_device) {
    EngineDesc d = engine().desc();
    if (const std::string layout = arg(args, "--speakers"); !layout.empty() && !layout_from_name(layout, d.channels)) {
        std::fputs("audio: --speakers takes auto, mono, stereo, quad, 5.1 or 7.1\n", stderr);
        return false;
    }
    if (const std::string objects = arg(args, "--objects"); !objects.empty()) {
        d.object_audio = true;
        d.object_renderer = objects == "native" ? std::string() : objects;
    }
    d.device = arg(args, "--device", fallback_device);
    d.period_frames = static_cast<std::uint32_t>(num(args, "--period", d.period_frames));
    d.rate = static_cast<std::uint32_t>(num(args, "--rate", d.rate));
    std::string error;
    if (!engine().start(d, error)) {
        std::fprintf(stderr, "audio: %s\n", error.c_str());
        return false;
    }
    return true;
}

bool check(bool ok, const char* what) {
    if (!ok) core::emit(core::Severity::Error, "audio", what);
    return ok;
}

}  // namespace command_detail

namespace {
using namespace command_detail;
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value device_json(const DeviceInfo& i) {
    Object o;
    o.emplace_back("backend", i.backend);
    o.emplace_back("name", i.name);
    o.emplace_back("rate", static_cast<std::int64_t>(i.rate));
    o.emplace_back("channels", static_cast<std::int64_t>(i.channels));
    o.emplace_back("layout", std::string(layout_name(mixer_channels(i.speakers, i.channels))));
    o.emplace_back("period_frames", static_cast<std::int64_t>(i.period_frames));
    o.emplace_back("buffer_frames", static_cast<std::int64_t>(i.buffer_frames));
    o.emplace_back("frames_per_burst", static_cast<std::int64_t>(i.frames_per_burst));
    o.emplace_back("measured_output_latency_ms", i.measured_output_latency < 0 ? -1.0 : i.measured_output_latency * 1000);
    o.emplace_back("device_latency_ms", i.device_latency * 1000);
    o.emplace_back("output_latency_ms", i.output_latency() * 1000);
    return Value(std::move(o));
}

// The voices at the object renderer: where each is from the listener and how loud.
Value objects_value(const Engine& e) {
    Array objects;
    for (const Engine::ObjectState& s : e.objects()) {
        Array at;
        at.emplace_back(static_cast<double>(s.position.x));
        at.emplace_back(static_cast<double>(s.position.y));
        at.emplace_back(static_cast<double>(s.position.z));
        objects.emplace_back(Value(Object{{"object", Value(static_cast<std::int64_t>(s.object))}, {"position", Value(std::move(at))}, {"peak", Value(static_cast<double>(s.peak))}}));
    }
    return Value(std::move(objects));
}

// devices: the registered backends and the default endpoint as it opens
int cmd_devices(std::span<const std::string_view> args) {
    Array backends;
    for (const std::string& b : device_backends()) backends.emplace_back(b);
    Object o;
    o.emplace_back("backends", std::move(backends));
    if (start(args, "")) o.emplace_back("default", device_json(engine().device_info()));
    engine().stop();
    print(Value(std::move(o)));
    return 0;
}

// latency: a click played every 100 ms, from the play call to the output time the device reports for its first frame
int cmd_latency(std::span<const std::string_view> args) {
    if (!start(args, "")) return 1;
    Engine& e = engine();
    e.reset();
    std::string error;
    const ClipRef click = make_clip(tone(0, 0.01, e.impl().rate, 0.5f, true), ClipFormat::Pcm16, "click", error);
    const int plays = static_cast<int>(num(args, "--plays", 50));
    std::vector<double> ms;
    PlaybackParams p;
    p.spatial = SpatialMode::TwoD;
    for (int i = 0; i < plays; ++i) {
        const std::int64_t before = e.last_start_latency_ns();
        const std::int64_t issued = platform::monotonic_ns();
        (void)e.play(click, p);
        // until the mixer reports this play's start (at most 2 s), and at least the 100 ms between clicks
        while ((e.last_start_latency_ns() == before && platform::monotonic_ns() < issued + 2'000'000'000) || platform::monotonic_ns() < issued + 100'000'000) {
            e.frame(0.002);
            platform::sleep_ns(2'000'000);
        }
        const std::int64_t got = e.last_start_latency_ns();
        if (got != before && got > 0) ms.push_back(static_cast<double>(got) / 1e6);
    }
    const DeviceInfo info = e.device_info();
    e.stop();
    Object o;
    o.emplace_back("device", device_json(info));
    o.emplace_back("plays", plays);
    o.emplace_back("measured", static_cast<std::int64_t>(ms.size()));
    if (!ms.empty()) {
        std::sort(ms.begin(), ms.end());
        double sum = 0;
        for (double m : ms) sum += m;
        o.emplace_back("min_ms", ms.front());
        o.emplace_back("median_ms", ms[ms.size() / 2]);
        o.emplace_back("mean_ms", sum / static_cast<double>(ms.size()));
        o.emplace_back("max_ms", ms.back());
    } else {
        o.emplace_back("note", "the backend reports no output time (the offline device)");
    }
    print(Value(std::move(o)));
    return 0;
}

// surfaces: a project's surface table and every sound group its stops name, checked
int cmd_surfaces(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs("usage: jage audio surfaces <project>\n", stderr); return 2; }
    const std::string project(args[0]);
    Engine& e = engine();
    EngineDesc d = project_engine_desc(project);
    d.device = "offline";
    std::string error;
    if (!e.start(d, error)) { std::fprintf(stderr, "audio surfaces: %s\n", error.c_str()); return 1; }
    if (!load_surface_table(project, 0, error)) { std::fprintf(stderr, "audio surfaces: %s\n", error.c_str()); e.stop(); return 1; }
    SurfaceTable t;
    (void)surface_table(0, t);
    Object o;
    o.emplace_back("table", surface_table_to_json(t));
    Array groups;
    std::int64_t missing = 0;
    static constexpr const char* kStops[3] = {"dry", "damp", "wet"};
    for (const SurfaceGroupCheck& c : check_surface_groups(0)) {
        missing += c.found ? 0 : 1;
        groups.emplace_back(Value(Object{{"surface", Value(c.surface)}, {"kind", Value(std::string(surface_kind_name(c.kind)))}, {"stop", Value(kStops[c.stop])}, {"group", Value(c.group)}, {"found", Value(c.found)}}));
    }
    o.emplace_back("groups", Value(std::move(groups)));
    o.emplace_back("missing", missing);
    print(Value(std::move(o)));
    clear_surface_tables();
    e.stop();
    return missing == 0 ? 0 : 1;
}

// environment: a scene's zones at a listener point, as the engine folds them (manual 30, "Audio zones")
bool parse_point(const std::string& text, Vec3& out) {
    float v[3]{};
    if (std::sscanf(text.c_str(), "%f,%f,%f", &v[0], &v[1], &v[2]) != 3) return false;
    out = {v[0], v[1], v[2]};
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

int cmd_environment(std::span<const std::string_view> args) {
    if (args.size() < 2 || args[0].starts_with("--") || args[1].starts_with("--")) {
        std::fputs("usage: jage audio environment <project> <scene> --listener x,y,z [--source x,y,z]\n", stderr);
        return 2;
    }
    Vec3 at{}, source{};
    const std::string source_text = arg(args, "--source");
    if (!parse_point(arg(args, "--listener"), at) || (!source_text.empty() && !parse_point(source_text, source))) {
        std::fputs("audio environment: --listener and --source take x,y,z\n", stderr);
        return 2;
    }
    scene::Project project;
    std::string error;
    if (!project.open(args[0], error)) { std::fprintf(stderr, "audio environment: %s\n", error.c_str()); return 1; }
    scene::Document doc, expanded;
    std::vector<scene::Issue> issues;
    if (!project.load_document(args[1], doc, issues, error)) { std::fprintf(stderr, "audio environment: %s\n", error.c_str()); return 1; }
    scene::PrefabCache cache;
    if (!scene::expand_prefabs(doc, scene::project_prefab_loader(project, cache), expanded, issues)) { std::fputs("audio environment: the scene's prefabs do not expand\n", stderr); return 1; }
    if (!start(args, "offline")) return 1;
    Engine& e = engine();
    e.reset();
    // the project's mixer, groups and music, as the player and the editor define them, so zones name its buses and snapshots
    std::vector<std::string> audio_issues;
    (void)load_project_audio(project.folder(), audio_issues);
    for (const std::string& i : audio_issues) core::emit(core::Severity::Warning, "audio", i);
    scene::link_builtin_components();
    physics::link_physics_components();
    link_components();
    Value out;
    {
        ecs::World world;
        (void)scene::instantiate(expanded, world);
        // the document's own listeners stay out: the one heard stands at --listener
        std::vector<ecs::Entity> others;
        ecs::Query listeners(world, ecs::QueryDesc{{ecs::type_id<AudioListener>()}, {}, {}, {}, true});
        for (ecs::ChunkView& v : listeners.chunks()) for (const ecs::Entity en : v.entities()) others.push_back(en);
        for (const ecs::Entity en : others) world.remove(en, ecs::type_id<AudioListener>());
        const ecs::Entity ears = world.create<scene::Transform, AudioListener>();
        world.get<scene::Transform>(ears)->position = {at.x, at.y, at.z};
        scene::TransformSystem transforms;
        (void)transforms.update(world);
        physics::sync(world);
        attach_world(world, project.folder());
        host_frame(1.0 / 60);
        Object o;
        o.emplace_back("scene", std::string(args[1]));
        Array l;
        l.emplace_back(static_cast<double>(at.x));
        l.emplace_back(static_cast<double>(at.y));
        l.emplace_back(static_cast<double>(at.z));
        o.emplace_back("at", std::move(l));
        o.emplace_back("environment", environment_value(e));
        if (!source_text.empty()) {
            ZoneFold fold;
            e.zones_at(source, fold);
            o.emplace_back("source", fold_value(fold, e.zones()));
            PathResult path;
            e.path_to(source, path);
            o.emplace_back("path", path_value(e.environment(), path));
        }
        out = Value(std::move(o));
        detach_world(world);
        physics::release(world);
    }
    e.reset();
    print(out);
    return 0;
}

// play: a file or a tone through the device, optionally captured, from a point around the listener and under a recorded head
int cmd_play(std::span<const std::string_view> args) {
    const std::string file = !args.empty() && !args[0].starts_with("--") ? std::string(args[0]) : std::string();
    PlaybackParams p;
    PlayOptions options;
    p.spatial = SpatialMode::TwoD;
    if (const std::string at = arg(args, "--at"); !at.empty()) {
        if (!parse_point(at, options.position)) { std::fputs("audio: --at takes x,y,z in metres from the listener: right, up and towards the back\n", stderr); return 2; }
        p.spatial = SpatialMode::ThreeD;
    }
    HeadTrack head;
    if (const std::string session = arg(args, "--head"); !session.empty()) {
        std::string text, why;
        if (!platform::read_text(session, text)) why = platform::read_failure(session);
        if (!why.empty() || !HeadTrack::parse(text, head, why)) { std::fprintf(stderr, "audio: the head session %s: %s\n", session.c_str(), why.c_str()); return 1; }
    }
    if (!start(args, "")) return 1;
    Engine& e = engine();
    e.reset();
    std::string error;
    ClipRef clip = file.empty() ? make_clip(tone(num(args, "--hz", 440), num(args, "--seconds", 1), e.impl().rate, 0.3f), ClipFormat::Float32, "tone", error) : load_clip_file(file, e.desc().clips, error);
    if (clip != nullptr && !wait_clip(clip, error)) clip = nullptr;
    if (clip == nullptr) { std::fprintf(stderr, "audio: %s\n", error.c_str()); e.stop(); return 1; }
    const std::string capture = arg(args, "--capture");
    if (!capture.empty() && !e.start_capture(capture, error)) { std::fprintf(stderr, "audio: %s\n", error.c_str()); e.stop(); return 1; }
    e.set_listener(Listener{});
    if (!head.samples.empty()) e.set_head_pose(head.at(0));
    const VoiceHandle h = e.play(clip, p, options);
    const double seconds = std::min(num(args, "--seconds", clip->info.seconds()), clip->info.seconds()) + 0.2;
    const bool offline = e.device_info().backend == "offline";
    for (double t = 0; t < seconds && e.active(h); t += 0.01) {
        if (!head.samples.empty()) e.set_head_pose(head.at(t));
        e.frame(0.01);
        if (!offline) platform::sleep_ns(10'000'000);
    }
    e.frame(0.1);
    std::printf("played %s: %.3f s, %u Hz, %u channels, %s on %s\n", clip->info.name.c_str(), clip->info.seconds(), clip->info.rate, clip->info.channels,
                clip->info.streamed() ? "streamed" : "in memory", e.device_info().backend.c_str());
    const Stats stats = e.stats();
    std::printf("device %s: burst %u frames, output latency %.3f ms, measured latency %.3f ms, underruns %llu\n",
                stats.backend.c_str(), stats.frames_per_burst, stats.output_latency * 1000,
                stats.measured_output_latency < 0 ? -1.0 : stats.measured_output_latency * 1000, static_cast<unsigned long long>(stats.underruns));
    const ObjectInfo renderer = e.object_renderer();
    std::printf("mixed in %s for the device's %u channels, objects %s%s\n", std::string(layout_name(stats.mix_channels)).c_str(), stats.channels,
                renderer.name.empty() ? "off" : ("by " + renderer.name + " for " + renderer.output).c_str(), head.samples.empty() ? "" : ", head tracked");
    e.stop();
    return 0;
}

// a track's clips made before it plays, so a change falls where it was asked for
bool ready_track(Engine& e, TrackId id, std::string& error) {
    const MusicTrackDesc* const found = e.track(id);
    if (found == nullptr) return false;
    MusicTrackDesc t = *found;
    for (Stem& stem : t.stems) if (!wait_clip(stem.clip, error)) return false;
    return e.define_track(t) == id;
}

// music: a project's tracks, or one played with a change, a stinger or a parameter at a time, and what the music told on the way
int cmd_music(std::span<const std::string_view> args) {
    if (args.empty() || args[0].starts_with("--")) {
        std::fputs("usage: jage audio music <project> [<track>] [--at S] [--to <track>|none] [--stinger <clip>] [--sync now|beat|bar|marker|end] [--marker <name>] [--fade-out S] [--fade-in S] "
                   "[--set <parameter>=<value>[:<seconds>]] [--seconds N] [--capture <wav>] [--device <backend>]\n", stderr);
        return 2;
    }
    const bool plays = args.size() > 1 && !args[1].starts_with("--");
    MusicTransition how;
    how.marker = arg(args, "--marker");
    how.fade_out = static_cast<float>(std::max(0.0, num(args, "--fade-out", 0)));
    how.fade_in = static_cast<float>(std::max(0.0, num(args, "--fade-in", 0)));
    if (!how.marker.empty()) how.sync = MusicSync::Marker;
    if (const std::string sync = arg(args, "--sync"); !sync.empty() && !parse_music_sync(sync, how.sync)) { std::fputs("audio music: --sync takes now, beat, bar, marker or end\n", stderr); return 2; }
    const std::string set = arg(args, "--set");
    const std::size_t equals = set.find('=');
    if (!set.empty() && (equals == std::string::npos || equals == 0)) { std::fputs("audio music: --set takes <parameter>=<value>[:<seconds>]\n", stderr); return 2; }
    scene::Project project;
    std::string error;
    if (!project.open(args[0], error)) { std::fprintf(stderr, "audio music: %s\n", error.c_str()); return 1; }
    if (!start(args, plays ? "" : "offline")) return 1;
    Engine& e = engine();
    e.reset();
    std::vector<std::string> issues;
    (void)load_project_audio(project.folder(), issues);
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "audio", i);
    if (!plays) {
        Array tracks;
        for (TrackId id = 1; const MusicTrackDesc* t = e.track(id); ++id) tracks.push_back(track_to_json(*t));
        e.stop();
        print(Value(Object{{"tracks", Value(std::move(tracks))}}));
        return 0;
    }
    const auto refuse = [&](const std::string& why) { std::fprintf(stderr, "audio music: %s\n", why.c_str()); e.reset(); e.stop(); return 1; };
    const auto prepared = [&](const std::string& name, TrackId& id) {
        id = e.find_track(name);
        if (id == 0) error = "no track " + name + " in the project";
        return id != 0 && ready_track(e, id, error);
    };
    TrackId track = 0, to = 0;
    if (!prepared(std::string(args[1]), track)) return refuse(error);
    const std::string to_name = arg(args, "--to"), stinger = arg(args, "--stinger");
    if (!to_name.empty() && to_name != "none" && !prepared(to_name, to)) return refuse(error);
    ClipRef sting;
    if (!stinger.empty()) {
        const assets::AssetId id = assets::AssetId::parse(stinger);
        const std::string inside = platform::join(platform::join(project.folder(), "assets"), stinger);
        sting = id.value != 0 ? load_clip_asset(project.folder(), id.value, e.desc().clips, error) : load_clip_file(platform::exists(inside) ? inside : stinger, e.desc().clips, error);
        if (sting == nullptr || !wait_clip(sting, error)) return refuse(error);
    }
    if (const std::string capture = arg(args, "--capture"); !capture.empty() && !e.start_capture(capture, error)) return refuse(error);
    Music& m = e.music();
    std::vector<MusicEvent> events;
    m.on_event([&](const MusicEvent& event) { events.push_back(event); });
    m.play(track, 0);
    const double ask = std::max(0.0, num(args, "--at", 1));
    const int frames = core::saturate_cast<int>(std::ceil(std::clamp(num(args, "--seconds", 10), 0.0, 3600.0) * 100));
    const bool offline = e.device_info().backend == "offline", asks = !to_name.empty() || !stinger.empty() || !set.empty();
    Value asked;
    for (int i = 0; i < frames; ++i) {
        if (asks && asked.is_null() && i * 0.01 >= ask) {
            Object o{{"seconds", Value(i * 0.01)}};
            if (!set.empty()) {
                const std::string name = set.substr(0, equals), value = set.substr(equals + 1);
                const std::size_t over = value.find(':');
                if (!e.set_parameter(name, static_cast<float>(std::atof(value.c_str())), over == std::string::npos ? 0 : std::atof(value.c_str() + over + 1))) return refuse("no parameter " + name);
                o.emplace_back("set", set);
            }
            if (!stinger.empty()) o.emplace_back("stinger", m.stinger({sting, "", 1, how.sync, how.marker}));
            if (!to_name.empty()) {
                (void)m.transition(to, how);
                o.emplace_back("to", to_name);
                o.emplace_back("in", m.state().until);
            }
            asked = Value(std::move(o));
        }
        e.frame(0.01);
        if (!offline) platform::sleep_ns(10'000'000);
    }
    Value state = music_value(e);
    const double rate = e.impl().rate, first = events.empty() ? 0 : static_cast<double>(events.front().frame);
    Array told;
    for (const MusicEvent& event : events) {
        Value x = music_event_value(event);
        x.set("track", e.track(event.track) != nullptr ? e.track(event.track)->id : std::string());
        x.set("seconds", (static_cast<double>(event.frame) - first) / rate);
        told.push_back(std::move(x));
    }
    Object out{{"device", Value(e.device_info().backend)}, {"rate", Value(static_cast<std::int64_t>(e.impl().rate))}, {"asked", std::move(asked)}, {"events", Value(std::move(told))}, {"music", std::move(state)}};
    m.on_event({});
    e.reset();
    e.stop();
    print(Value(std::move(out)));
    return 0;
}

int cmd_say(std::span<const std::string_view> args) {
    if (args.size() < 2 || args[0].starts_with("--") || args[1].starts_with("--")) {
        std::fputs("usage: jage audio say <project> <term> [--language <code>] [--bus <name>] [--capture <wav>] [--device <backend>]\n", stderr);
        return 2;
    }
    const auto refuse = [](const std::string& why) { std::fprintf(stderr, "audio say: %s\n", why.c_str()); return 1; };
    scene::Project project;
    text::LocalizationManager words;
    std::string error;
    if (!project.open(args[0], error) || !load_project_words(project.folder(), words, error)) return refuse(error);
    if (const std::string code = arg(args, "--language"); !code.empty() && !words.set_language(code)) return refuse("no language " + code);
    SpokenLine line;
    if (!spoken_line(words, args[1], line)) return refuse("no line " + std::string(args[1]));
    if (!start(args, "")) return 1;
    Engine& e = engine();
    e.reset();
    std::vector<std::string> issues;
    (void)load_project_audio(project.folder(), issues);
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "audio", i);
    const auto close = [&] { e.reset(); e.stop(); };
    if (const std::string capture = arg(args, "--capture"); !capture.empty() && !e.start_capture(capture, error)) { close(); return refuse(error); }
    VoiceOver& voices = e.voice_over();
    voices.queue_events(true);
    LineOptions how;
    how.project = project.folder();
    if (const std::string bus = arg(args, "--bus"); !bus.empty()) how.bus = bus;
    const LineHandle said = voices.say(line, how);
    const bool offline = e.device_info().backend == "offline";
    Array told;
    bool silent = false;
    double seconds = 0;
    // a track's length bounds a line; ten minutes bound a clip nobody can make
    for (int i = 0; i < 60'000 && voices.active(said); ++i) {
        e.frame(0.01);
        const std::vector<LineState> lines = voices.lines();
        if (!lines.empty() && lines[0].started) { silent = lines[0].silent; seconds = lines[0].seconds; }
        const std::vector<LineEvent> events = voices.take_events();
        for (const LineEvent& event : events) {
            Value x = line_event_value(event);
            x.set("seconds", seconds);
            told.push_back(std::move(x));
        }
        if (!offline || told.empty()) platform::sleep_ns(10'000'000);
    }
    Object out{{"device", Value(e.device_info().backend)}, {"term", Value(line.term)}, {"speaker", Value(line.speaker)}, {"clip", Value(line.clip)}, {"language", Value(line.spoken_language)}, {"silent", Value(silent)}, {"events", Value(std::move(told))}};
    close();
    print(Value(std::move(out)));
    return 0;
}

std::uint32_t preset_index(std::string_view s) { return s == "overcast" ? 1u : s == "rain" ? 2u : s == "storm" ? 3u : 0u; }

Value run_value(const WeatherRunReport& r) {
    Object o;
    char hash[24];
    std::snprintf(hash, sizeof hash, "0x%016llx", static_cast<unsigned long long>(r.hash));
    o.emplace_back("hash", std::string(hash));
    o.emplace_back("frames", static_cast<std::int64_t>(r.frames));
    o.emplace_back("blocks", static_cast<std::int64_t>(r.blocks));
    o.emplace_back("workers", static_cast<std::int64_t>(r.workers));
    Array tracks;
    for (const WeatherRunTrack& t : r.tracks) {
        Object x;
        x.emplace_back("name", t.name);
        x.emplace_back("min", static_cast<double>(t.min));
        x.emplace_back("max", static_cast<double>(t.max));
        x.emplace_back("first", static_cast<double>(t.first));
        x.emplace_back("last", static_cast<double>(t.last));
        x.emplace_back("lowest", static_cast<double>(t.lowest));
        x.emplace_back("highest", static_cast<double>(t.highest));
        x.emplace_back("max_step", static_cast<double>(t.max_step));
        x.emplace_back("max_step_percent_of_range", t.max > t.min ? 100.0 * static_cast<double>(t.max_step) / static_cast<double>(t.max - t.min) : 0.0);
        x.emplace_back("max_step_percent_of_excursion", t.highest > t.lowest ? 100.0 * static_cast<double>(t.max_step) / static_cast<double>(t.highest - t.lowest) : 0.0);
        x.emplace_back("max_step_at", t.max_step_at);
        x.emplace_back("max_step_block_frames", static_cast<std::int64_t>(t.max_step_frames));
        tracks.emplace_back(std::move(x));
    }
    o.emplace_back("tracks", std::move(tracks));
    o.emplace_back("source_us_median", r.source_us_median);
    o.emplace_back("source_us_max", r.source_us_max);
    o.emplace_back("slow_frames", static_cast<std::int64_t>(r.slow_frames));
    o.emplace_back("source_cpu_us_max", r.source_cpu_us_max);
    o.emplace_back("source_us_first", r.source_us_first);
    o.emplace_back("source_us_max_after_first", r.source_us_max_after);
    o.emplace_back("wall_seconds", r.wall_seconds);
    o.emplace_back("sampler_stalls", static_cast<std::int64_t>(r.sampler_stalls));
    o.emplace_back("sampler_builds", static_cast<std::int64_t>(r.sampler_builds));
    o.emplace_back("gust_raw_rate", static_cast<double>(r.gust_raw_rate));
    o.emplace_back("gust_limited", static_cast<std::int64_t>(r.gust_limited));
    o.emplace_back("gust_max_deviation", static_cast<double>(r.gust_max_deviation));
    o.emplace_back("gust_rms_deviation", static_cast<double>(r.gust_rms_deviation));
    o.emplace_back("rain_rms_first", static_cast<double>(r.rms_first));
    o.emplace_back("rain_rms_last", static_cast<double>(r.rms_last));
    o.emplace_back("rain_rms_worst_drop", static_cast<double>(r.rms_worst_drop));
    o.emplace_back("rain_dropouts", static_cast<std::int64_t>(r.dropouts));
    return Value(std::move(o));
}

// weather: a transition rendered offline with the weather source in a simulation; every parameter's largest step between two blocks
int cmd_weather(std::span<const std::string_view> args) {
    WeatherRunDesc d;
    d.from = preset_index(arg(args, "--from", "clear"));
    d.to = preset_index(arg(args, "--to", "storm"));
    d.seconds = num(args, "--seconds", 60);
    d.hz = static_cast<std::uint32_t>(num(args, "--hz", 60));
    d.listener = {static_cast<float>(num(args, "--x", 0)), static_cast<float>(num(args, "--y", 3)), static_cast<float>(num(args, "--z", 0))};
    d.zone = std::any_of(args.begin(), args.end(), [](std::string_view a) { return a == "--zone"; });
    d.rain_layer = arg(args, "--rain-layer", "on") != "off";
    d.capture = arg(args, "--capture");
    d.workers = static_cast<std::uint32_t>(num(args, "--workers", 0));
    d.gustiness = static_cast<float>(num(args, "--gustiness", -1));
    d.seed = static_cast<std::uint32_t>(num(args, "--seed", 1));
    d.drive = num(args, "--drive", 0);
    d.pace = num(args, "--pace", 0);
    const WeatherRunReport r = run_weather_audio(d);
    const std::string trace = arg(args, "--trace");
    if (!trace.empty()) {
        std::string text = "frame,frames,rms";
        for (const ParameterDesc& p : weather_parameters()) text += "," + p.name;
        text += "\n";
        for (const Engine::ParameterBlock& b : r.blocks_trace) {
            char line[64];
            std::snprintf(line, sizeof line, "%llu,%u,%.9g", static_cast<unsigned long long>(b.frame), b.frames, static_cast<double>(b.rms));
            text += line;
            for (std::size_t i = 0; i < weather_parameters().size(); ++i) {
                std::snprintf(line, sizeof line, ",%.9g", static_cast<double>(b.values[i]));
                text += line;
            }
            text += "\n";
        }
        if (!platform::write_text(trace, text)) { std::fprintf(stderr, "audio: cannot write %s\n", trace.c_str()); return 1; }
    }
    print(run_value(r));
    return 0;
}

int cmd_audio(std::span<const std::string_view> args) {
    if (args.empty()) {
        std::fputs(core::usage_text(*core::find_command("audio")).c_str(), stdout);
        return 2;
    }
    const std::span<const std::string_view> rest = args.subspan(1);
    if (args[0] == "microphones") { print(microphone_list()); return 0; }
    if (args[0] == "devices") return cmd_devices(rest);
    if (args[0] == "latency") return cmd_latency(rest);
    if (args[0] == "bench") {
        if (const auto part = core::command_part("audio", args)) return part(args);
        if (!arg(rest, "--effect").empty()) return cmd_effect_bench(rest);
        std::fputs(core::usage_text(*core::find_command("audio")).c_str(), stdout);
        return 2;
    }
    if (args[0] == "ir") return cmd_ir(rest);
    if (args[0] == "surfaces") return cmd_surfaces(rest);
    if (args[0] == "environment") return cmd_environment(rest);
    if (args[0] == "play") return cmd_play(rest);
    if (args[0] == "music") return cmd_music(rest);
    if (args[0] == "say") return cmd_say(rest);
    if (args[0] == "stats") { print(stats_value()); return 0; }
    if (args[0] == "parameters") { print(parameters_value()); return 0; }
    if (args[0] == "weather") return cmd_weather(rest);
    std::fprintf(stderr, "audio: unknown subcommand %s\n", std::string(args[0]).c_str());
    return 2;
}

// A line's clip offline on the fixed clock: it starts at once, shows its words, opens the mouth on the voice and ends with the clip.
bool probe_voice_over() {
    const std::string folder = platform::join(platform::process_temp_directory(), "voice-over-probe");
    assets::AudioClip c = tone(220, 0.6, 48000, 0.4f);
    c.samples.insert(c.samples.begin(), 14400, 0.0f);
    std::string error;
    if (!check(platform::create_directories(platform::join(folder, "assets/voice")) && platform::write_file(platform::join(folder, "assets/voice/ah.wav"), assets::encode_wav(c)), "the probe's clip is written")) return false;
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    const std::string before = project_folder();
    const bool fixed = scripting::fixed_clock();
    set_project_folder(folder);
    scripting::set_fixed_clock(true);
    VoiceOver& voices = e.voice_over();
    voices.queue_events(true);
    const LineHandle line = voices.say({"probe/ah", "Probe", "voice/ah.wav", "en", "Ah, a", "en", "Ah, a", "en"});
    bool ok = check(line != 0, "the line is taken");
    float mouth = 0;
    std::string heard;
    for (int i = 0; i < 90; ++i) {
        e.frame(1.0 / 60);
        float w[assets::kVisemeCount];
        if (voices.visemes(line, w)) mouth = std::max(mouth, w[static_cast<std::size_t>(assets::Viseme::AA)]);
        const std::vector<LineEvent> events = voices.take_events();
        for (const LineEvent& event : events) heard += (event.kind == LineEventKind::Started ? "s" : event.kind == LineEventKind::Ended ? "e" : event.text.empty() ? "." : "c");
    }
    ok &= check(heard == "sc.e", "a line starts, shows its cue, takes it away and ends");
    ok &= check(mouth > 0.3f, "the mouth opens on the voice");
    scripting::set_fixed_clock(fixed);
    set_project_folder(before);
    e.reset();
    e.stop();
    return ok;
}

// The mixer offline: a 2D tone's level, a group one-shot ending, a bus duck, a reverb tail, a 3D pan.
bool probe_mixer() {
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    std::string error;
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    bool ok = true;
    const ClipRef sine = make_clip(tone(440, 1.0, 48000, 0.5f), ClipFormat::Pcm16, "sine", error);
    PlaybackParams p;
    p.spatial = SpatialMode::TwoD;
    p.loop = true;
    (void)e.play(sine, p);
    e.frame(0.5);
    const std::vector<BusState> b = e.buses();
    ok &= check(!b.empty() && b[0].meter.rms > 0.3f && b[0].meter.rms < 0.4f && b[0].meter.peak <= 1.0f, "a 2D sine of amplitude 0.5 meters at its RMS of 0.354 on the master");
    e.stop_all();
    SoundGroupDesc g;
    g.id = "probe.shot";
    g.variations.push_back(Variation{make_clip(tone(880, 0.1, 48000, 0.3f), ClipFormat::Adpcm, "shot", error)});
    g.params.spatial = SpatialMode::TwoD;
    const VoiceHandle shot = e.play(e.define_group(g));
    ok &= check(e.active(shot), "a group one-shot starts");
    e.frame(0.3);
    ok &= check(!e.active(shot), "the one-shot ends with its clip");
    Listener l;
    e.set_listener(l, true);
    PlaybackParams q;
    q.loop = true;
    PlayOptions right;
    right.position = {5, 0, 0};
    (void)e.play(sine, q, right);
    e.frame(0.3);
    const PanGains g3 = pan(listener_local(l, right.position), 2, 0);
    ok &= check(g3.g[1] > 0.99f && g3.g[0] < 0.05f, "a source to the right pans to the right channel");
    e.stop_all();
    BusDesc muted;
    muted.id = "probe.muted";
    const BusId mb = e.define_bus(muted);
    e.set_bus_mute(mb, true);
    PlaybackParams on_muted = p;
    on_muted.bus = "probe.muted";
    const VoiceHandle parked = e.play(sine, on_muted);
    e.frame(0.05);
    ok &= check(e.active(parked) && e.voice(parked).virtualized && !e.voice(parked).real, "a voice on a muted bus holds no mixer voice");
    e.set_bus_mute(mb, false);
    e.frame(0.05);
    ok &= check(e.voice(parked).real, "unmuted, it holds one again in the next frame");
    e.reset();
    e.stop();
    return ok;
}

// Command-to-speaker latency on this machine's native device (null where it has none): silent clicks, so a test run makes no sound.
bool probe_latency() {
    Engine& e = engine();
    EngineDesc d;
    std::string error, device;
    if (platform::get_env("JAGE_AUDIO_DEVICE", device) && device != "offline") d.device = device;
    bool ok = true;
    // a miss on a loaded machine plays the clicks again on a device opened again
    const auto clicks = [&] {
        if (!check(e.start(d, error), "an output device opens (the native one, else null)")) { ok = false; return 0.0; }
        e.reset();
        const ClipRef silent = make_clip(tone(0, 0.01, e.impl().rate, 0.0f), ClipFormat::Pcm16, "silent click", error);
        PlaybackParams p;
        p.spatial = SpatialMode::TwoD;
        std::vector<double> ms;
        int unstarted = 0;
        for (int i = 0; i < 10; ++i) {
            const std::int64_t before = e.last_start_latency_ns();
            (void)e.play(silent, p);
            // each play is waited for until the mixer reports its start, so a slow host never credits one play's latency to the next
            const std::int64_t until = platform::monotonic_ns() + 2'000'000'000;
            while (e.last_start_latency_ns() == before && platform::monotonic_ns() < until) {
                e.frame(0.002);
                platform::sleep_ns(2'000'000);
            }
            if (e.last_start_latency_ns() == before) ++unstarted;
            else if (e.last_start_latency_ns() > 0) ms.push_back(static_cast<double>(e.last_start_latency_ns()) / 1e6);
        }
        const DeviceInfo info = e.device_info();
        const Stats stats = e.stats();
        e.reset();
        e.stop();
        std::sort(ms.begin(), ms.end());
        const double median = ms.empty() ? 0 : ms[ms.size() / 2];
        const bool reached = ms.size() == 10 && median > 0;
        char line[384];
        std::snprintf(line, sizeof line, "latency on %s (%s): median %.2f ms over %zu plays, period %u frames at %u Hz, device output latency %.2f ms, %d plays without a start time in 2 s, %llu callbacks, endpoint %s",
                      info.backend.c_str(), info.name.c_str(), median, ms.size(), info.period_frames, info.rate, info.output_latency() * 1000, unstarted, static_cast<unsigned long long>(stats.callbacks),
                      stats.device_alive ? "alive" : "gone");
        core::emit(reached ? core::Severity::Info : core::Severity::Warning, "audio", line);
        if (!check(reached, "every play reaches the output")) ok = false;
        return reached ? median : 0.0;  // a failed check is recorded, not waited for
    };
    const bool prompt = core::timing_bound("audio latency of the plays", core::Bound::Below, 250, "ms (the median of ten plays)", clicks);
    return check(prompt, "the plays reach the output within 250 ms") && ok;
}

// Parameters offline: a game parameter's target reached at its frame, a group's volume and pitch curves following it, a weighted snapshot.
bool probe_parameters() {
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    std::string error;
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    bool ok = true;
    // default 1, not 0: a voice whose curve gives 0 at its play parks without a mixer voice (gain 0, "Sound groups and voices")
    const ParamId speed = e.define_parameter(ParameterDesc{"probe.speed", 0, 100, 1});
    ok &= check(speed != kNoParameter && e.find_parameter("probe.speed") == speed && e.find_parameter(kWeatherRain) != kNoParameter, "a game parameter defines beside the weather's");
    SoundGroupDesc g;
    g.id = "probe.engine";
    g.params.loop = true;
    g.params.spatial = SpatialMode::TwoD;
    g.variations.push_back(Variation{make_clip(tone(375, 1.0, 48000, 0.5f), ClipFormat::Float32, "engine", error)});
    g.volume_curve = ParameterCurve{"probe.speed", {{0, 0}, {100, 1}}};
    g.pitch_curve = ParameterCurve{"probe.speed", {{0, 1}, {100, 2}}};
    const VoiceHandle v = e.play(e.define_group(g));
    e.trace_parameters(true);
    e.frame(0.05);
    const std::uint64_t set_at = e.mixer_frames();
    (void)e.set_parameter(speed, 50, 0.1);
    e.frame(0.2);
    e.trace_parameters(false);
    const std::vector<Engine::ParameterBlock> trace = e.take_parameter_trace();
    std::uint64_t reached = 0;
    bool rising = true;
    float last = 0;
    for (const Engine::ParameterBlock& b : trace) {
        const float x = b.values[speed];
        if (x < last) rising = false;
        last = x;
        if (reached == 0 && x == 50.0f) reached = b.frame + b.frames;
    }
    ok &= check(rising && reached >= set_at + 4800 && reached < set_at + 4800 + 256, "the target is reached on the block of its frame, 0.1 s on, rising per block");
    const VoiceState s = e.voice(v);
    // the last full block holds three periods of the tone at 1.5 times its pitch: its RMS is the gain's, 0.5 times 0.5 over root 2
    float rms = 0;
    for (const Engine::ParameterBlock& b : trace) if (b.frames == 256) rms = b.rms;
    ok &= check(s.parameter_gain == 0.5f && s.parameter_pitch == 1.5f && rms > 0.172f && rms < 0.182f, "the group's curves follow the parameter: half the gain, 1.5 times the pitch");
    BusDesc fx;
    fx.id = "probe.fx";
    (void)e.define_bus(fx);
    Snapshot fast;
    fast.name = "probe.fast";
    fast.buses.push_back(SnapshotBus{"probe.fx", -12, 0, 0, {}});
    fast.weight = ParameterCurve{"probe.speed", {{50, 0}, {100, 1}}};
    e.define_snapshot(fast);
    (void)e.set_parameter(speed, 75, 0);
    e.frame(0.02);
    float db = 1;
    for (const BusState& b : e.buses()) if (b.id == "probe.fx") db = b.snapshot_db;
    ok &= check(std::fabs(db + 6) < 1e-4f, "a snapshot weighted by the parameter blends half way at its curve's half");
    e.reset();
    e.stop();
    return ok;
}

// The weather at the listener: a 6 s Clear to Storm transition twice, every parameter continuous, no rain dropout; a drive into the fronts limited.
bool probe_weather_parameters() {
    WeatherRunDesc d;
    d.seconds = 6;
    const WeatherRunReport a = run_weather_audio(d);
    const WeatherRunReport b = run_weather_audio(d);
    bool ok = check(a.tracks.size() == weather_parameters().size() && a.hash == b.hash, "two runs give one hash");
    for (const WeatherRunTrack& t : a.tracks) ok &= check(t.max_step < 0.005f * (t.max - t.min), "a parameter moves less than 0.5 percent of its range between two blocks");
    const auto track = [&](std::string_view name) { for (const WeatherRunTrack& t : a.tracks) if (t.name == name) return t; return WeatherRunTrack{}; };
    ok &= check(track(kWeatherRain).first == 0 && track(kWeatherRain).last == 1, "the rain goes from Clear's 0 to Storm's 1");
    ok &= check(a.dropouts == 0 && a.rms_first < 0.001f && a.rms_last > 0.34f && a.rms_last < 0.36f, "the rain layer fades in without a dropout to the tone's RMS");
    WeatherRunDesc g;
    g.seconds = 8;
    g.gustiness = 1;
    g.drive = 20;
    g.rain_layer = false;
    const WeatherRunReport gusts = run_weather_audio(g);
    float gust_step = 1;
    for (const WeatherRunTrack& t : gusts.tracks) if (t.name == kWeatherGust) gust_step = t.max_step;
    ok &= check(gusts.gust_limited > 0 && gust_step < 0.005f, "a listener that drives into the fronts hears the gust move under 0.5 percent a block");
    engine().stop();
    return ok;
}

// An authored AudioSource with play_on_awake and a clip plays by its wake alone, in a world the probe attaches.
bool probe_authored_source() {
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    std::string error;
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    platform::ScopedTempDir project_temp("audio-authored-source");
    const std::string& project = project_temp.path();
    const std::vector<std::uint8_t> wav = assets::encode_wav(tone(440, 1.0, 48000, 0.5f));
    bool ok = check(platform::create_directories(platform::join(project, "assets")) && platform::write_file(platform::join(project, "assets/tone.wav"), wav) &&
                    platform::write_text(platform::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}}]})"),
                    "the probe's project is written");
    {
        ecs::World world;
        scene::link_builtin_components();
        link_components();
        const ecs::Entity src = world.create<scene::Transform, AudioSource>();
        AudioSource& s = *world.get<AudioSource>(src);
        s.clip.id = 0xa1;
        s.loop = true;
        s.spatial_blend = 0;
        attach_world(world, project);
        host_frame(0.05);
        ok &= check(e.active(source_voice(world, src.id())) && !world.get_read<AudioSource>(src)->playing, "a source with play_on_awake and a clip plays at its first read, its playing flag untouched");
        detach_world(world);
    }
    e.reset();
    e.stop();
    return ok;
}

}  // namespace

Value microphone_list() {
    Array result;
    for (const auto& device : jage::audio::microphones()) {
        Object row;
        row.emplace_back("id", device.id);
        row.emplace_back("name", device.name);
        result.emplace_back(std::move(row));
    }
    return Value(std::move(result));
}

Value stats_value() {
    const Engine& e = engine();
    const Stats s = e.stats();
    Object o;
    o.emplace_back("running", e.running());
    o.emplace_back("backend", s.backend);
    o.emplace_back("device", s.device);
    o.emplace_back("device_alive", s.device_alive);
    o.emplace_back("rate", static_cast<std::int64_t>(s.rate));
    o.emplace_back("channels", static_cast<std::int64_t>(s.channels));
    o.emplace_back("mix_channels", static_cast<std::int64_t>(s.mix_channels));
    o.emplace_back("mix_layout", std::string(layout_name(s.mix_channels)));
    o.emplace_back("period_frames", static_cast<std::int64_t>(s.period_frames));
    o.emplace_back("buffer_frames", static_cast<std::int64_t>(s.buffer_frames));
    o.emplace_back("frames_per_burst", static_cast<std::int64_t>(s.frames_per_burst));
    o.emplace_back("measured_output_latency_ms", s.measured_output_latency < 0 ? -1.0 : s.measured_output_latency * 1000);
    o.emplace_back("output_latency_ms", s.output_latency * 1000);
    o.emplace_back("cpu", s.cpu);
    o.emplace_back("mix_us", static_cast<double>(s.mix_ns) / 1000);
    o.emplace_back("callbacks", s.callbacks);
    o.emplace_back("frames", s.frames);
    o.emplace_back("underruns", s.underruns);
    o.emplace_back("stream_underruns", s.stream_underruns);
    o.emplace_back("dropped_commands", s.dropped_commands);
    {
        const EnvironmentState& env = e.environment();
        std::int64_t used = 0;
        for (const SlotState& slot : env.slots) used += slot.owner != SlotOwner::Free ? 1 : 0;
        Object en;
        en.emplace_back("zones", static_cast<std::int64_t>(env.zones));
        en.emplace_back("listener_zones", static_cast<std::int64_t>(env.listener.zones.size()));
        en.emplace_back("slots", static_cast<std::int64_t>(env.slots.size()));
        en.emplace_back("slots_used", used);
        en.emplace_back("slots_refused", static_cast<std::int64_t>(s.slots_refused));
        o.emplace_back("environment", std::move(en));
    }
    {
        Object su;
        su.emplace_back("raised", static_cast<std::int64_t>(s.surface_raised));
        su.emplace_back("events", static_cast<std::int64_t>(s.surface_events));
        su.emplace_back("voices", static_cast<std::int64_t>(s.surface_played));
        su.emplace_back("budget_dropped", static_cast<std::int64_t>(s.surface_budget_dropped));
        su.emplace_back("contacts_missed", static_cast<std::int64_t>(s.contacts_missed));
        o.emplace_back("surfaces", std::move(su));
    }
    o.emplace_back("lines", lines_value(engine().voice_over()));
    o.emplace_back("voices", s.voices);
    o.emplace_back("real", s.real);
    o.emplace_back("virtual", s.virtualized);
    o.emplace_back("silent", s.silent);
    const LoudnessState window = e.loudness_window();
    Value band = window_to_json(window.settings);
    band.set("hidden", window.hidden);
    if (window.top_db) {
        band.set("top_db", static_cast<double>(*window.top_db));
        band.set("floor_db", static_cast<double>(*window.top_db - window.settings.height_db));
    }
    o.emplace_back("loudness_window", std::move(band));
    o.emplace_back("music", s.music);
    o.emplace_back("streams", s.streams);
    o.emplace_back("bed_parts", s.bed_parts);
    o.emplace_back("object_renderer", s.object_renderer);
    o.emplace_back("objects", objects_value(e));
    o.emplace_back("head_tracked", s.head_tracked);
    o.emplace_back("time", s.time);
    o.emplace_back("snapshot", e.active_snapshot());
    o.emplace_back("last_start_latency_ms", static_cast<double>(e.last_start_latency_ns()) / 1e6);
    Array buses;
    for (const BusState& b : e.buses()) {
        Object x;
        x.emplace_back("id", b.id);
        x.emplace_back("parent", b.parent);
        x.emplace_back("volume", static_cast<double>(b.volume));
        x.emplace_back("user_volume", static_cast<double>(b.user_volume));
        x.emplace_back("duck_gain", static_cast<double>(b.duck_gain));
        x.emplace_back("snapshot_db", static_cast<double>(b.snapshot_db));
        x.emplace_back("zone_db", static_cast<double>(b.zone_db));
        x.emplace_back("zone_lowpass_hz", static_cast<double>(b.zone_lowpass_hz));
        x.emplace_back("zone_highpass_hz", static_cast<double>(b.zone_highpass_hz));
        x.emplace_back("effective", static_cast<double>(b.effective));
        x.emplace_back("mute", b.mute);
        x.emplace_back("bypass_window", b.bypass_window);
        x.emplace_back("solo", b.solo);
        x.emplace_back("peak", static_cast<double>(b.meter.peak));
        x.emplace_back("rms", static_cast<double>(b.meter.rms));
        x.emplace_back("voices", b.voices);
        buses.emplace_back(std::move(x));
    }
    o.emplace_back("buses", std::move(buses));
    o.emplace_back("audio_sources", source_report());
    Array talkers;
    for (const auto& report : jage::audio::voice_report()) {
        Object row;
        row.emplace_back("world", static_cast<std::int64_t>(report.world));
        row.emplace_back("player", report.player);
        row.emplace_back("local", report.local);
        row.emplace_back("speaking", report.stats.speaking);
        row.emplace_back("input", static_cast<int>(report.stats.input));
        row.emplace_back("packets", static_cast<std::int64_t>(report.stats.packets));
        row.emplace_back("bytes", static_cast<std::int64_t>(report.stats.bytes));
        row.emplace_back("concealed", static_cast<std::int64_t>(report.stats.concealed));
        talkers.emplace_back(std::move(row));
    }
    o.emplace_back("voice_chat", std::move(talkers));
    Array groups;
    for (const std::string& g : e.group_ids()) groups.emplace_back(g);
    o.emplace_back("groups", std::move(groups));
    return Value(std::move(o));
}

Value stats_json() { return stats_value(); }

Value parameters_value() {
    Array out;
    for (const ParameterState& p : engine().parameters()) {  // lint: outlives-loop
        Object x;
        x.emplace_back("name", p.name);
        x.emplace_back("min", static_cast<double>(p.min));
        x.emplace_back("max", static_cast<double>(p.max));
        x.emplace_back("default", static_cast<double>(p.default_value));
        x.emplace_back("value", static_cast<double>(p.value));
        x.emplace_back("mixer", static_cast<double>(p.mixer));
        x.emplace_back("weather", p.weather);
        out.emplace_back(std::move(x));
    }
    return Value(std::move(out));
}

Value parameters_json() { return parameters_value(); }

void link_commands() noexcept {}

}  // namespace jage::audio

JAGE_COMMAND("audio", "audio", "Audio devices and microphones, command-to-speaker latency, the effect benchmark, impulse responses made, inspected and rendered, a project's surface table checked, a scene's audio zones, rooms and paths at a point, playing a file or a tone in a speaker layout, through the object renderer or under a recorded head, a project's music played with a change on its bar, a line said in a language, the engine's stats, the parameters, the weather at the listener rendered offline",
             "microphones | devices [--device <backend>] [--period <frames>] [--rate <hz>] [--speakers <layout>] | latency [--device <backend>] [--period <frames>] [--rate <hz>] [--plays N] | "
             "bench --effect <type> [--instances N] [--channels C] [--seconds S] [--block F] [--bands B] [--convolution <response>] | "
             "ir info <file> | ir make <room.json> --out <wav> | ir render <response> <clip> [<clip>]... --out <wav> [--dry <wav>] [--gap S] [--tail S] | surfaces <project> | "
             "environment <project> <scene> --listener x,y,z [--source x,y,z] | "
             "play [<file>] [--device <backend>] [--period <frames>] [--rate <hz>] [--speakers auto|mono|stereo|quad|5.1|7.1] [--objects native|<renderer>] [--at x,y,z] [--head <session>] [--hz H] [--seconds S] [--capture <wav>] | "
             "music <project> [<track>] [--at S] [--to <track>|none] [--stinger <clip>] [--sync now|beat|bar|marker|end] [--marker <name>] [--fade-out S] [--fade-in S] [--set <parameter>=<value>[:<seconds>]] [--seconds N] [--capture <wav>] [--device <backend>] | "
             "say <project> <term> [--language <code>] [--bus <name>] [--capture <wav>] [--device <backend>] | "
             "stats | parameters | weather [--from p] [--to p] [--seconds S] [--hz H] [--x X --y Y --z Z] [--zone] [--rain-layer on|off] [--workers N] [--gustiness G] [--seed N] [--drive V] [--pace P] [--capture <wav>] [--trace <csv>]", &jage::audio::cmd_audio, None,
             {.values = "device period rate speakers plays seconds effect "
                          "instances channels block bands gap tail listener source objects at hz to sync marker fade-out fade-in set language bus from x y z rain-layer "
                          "workers gustiness seed drive pace",
              .paths = "convolution out dry head capture stinger trace",
              .flags = "zone",
              .start = [](auto a) -> std::size_t { return a[0] == "ir" ? 4 : 1; }});
JAGE_TEST_SCENE_PROBE("mixer", "audio", &jage::audio::probe_mixer);
JAGE_TEST_SCENE_PROBE("voice_over", "audio", &jage::audio::probe_voice_over);
JAGE_TEST_SCENE_PROBE("latency", "audio", &jage::audio::probe_latency);
JAGE_TEST_SCENE_PROBE("parameters", "audio", &jage::audio::probe_parameters);
JAGE_TEST_SCENE_PROBE("weather_parameters", "audio", &jage::audio::probe_weather_parameters);
JAGE_TEST_SCENE_PROBE("authored-source", "audio", &jage::audio::probe_authored_source);
