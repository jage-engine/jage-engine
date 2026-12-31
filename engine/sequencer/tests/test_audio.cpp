#include <cmath>

#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sequencer/audio.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/sim/sim.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace {
namespace a = jage::audio;
namespace sq = jage::sequencer;

a::Engine& start(std::string_view backend = "offline") {
    auto& engine = a::engine();
    if (!engine.running() || engine.device_info().backend != backend) {
        engine.stop();
        a::EngineDesc desc;
        desc.device = backend;
        std::string error;
        JAGE_CHECK(engine.start(desc, error));
    }
    engine.reset();
    return engine;
}

sq::AudioItem sound() {
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(48000, 0.5f);
    std::string error;
    sq::AudioItem cue;
    cue.sound = a::make_clip(pcm, a::ClipFormat::Float32, "ramp", error);
    cue.start_ns = 250000000;
    cue.end_ns = 1250000000;
    return cue;
}
}  // namespace

JAGE_TEST(audio, scheduled_start_is_on_the_authored_sample_and_a_seek_restores_phase) {
    auto& e = start();
    e.frame(0.05);
    const jage::test::TempDir dir("sequence-audio");
    const auto path = dir.child("ramp.wav");
    std::string error;
    JAGE_CHECK(e.start_capture(path, error));
    sq::AudioTrack track;
    JAGE_CHECK(track.prepare(e, {sound()}, error));
    track.evaluate({-1, 500000000});
    e.frame(0.5);
    e.stop_capture();
    std::vector<std::uint8_t> data;
    jage::assets::AudioClip pcm;
    JAGE_CHECK(jage::platform::read_file(path, data) && jage::assets::decode_wav(data, pcm, error));
    std::size_t sample = 0;
    while (sample < pcm.frames() && std::abs(pcm.samples[sample * 2]) < 0.01f) ++sample;
    JAGE_CHECK(sample == 12000);
    const auto voice = track.voice(0);
    JAGE_CHECK(e.active(voice));
    track.evaluate({500000000, 850000000, sq::Move::Seek});
    e.frame(0.01);
    JAGE_CHECK(track.voice(0) == voice && std::abs(e.voice(voice).time - 0.61) < 0.001);
    track.evaluate({860000000, 0, sq::Move::Seek});
    JAGE_CHECK(!e.active(voice));
    track.evaluate({0, 750000000, sq::Move::Seek});
    e.frame(0.01);
    JAGE_CHECK(std::abs(e.voice(track.voice(0)).time - 0.51) < 0.001);
}

JAGE_TEST(audio, preview_is_silent_and_skip_applies_the_last_music_and_snapshot_without_a_shot) {
    auto& e = start();
    const auto shot = sound();
    a::MusicTrackDesc music;
    music.id = "lift";
    music.stems.push_back({shot.sound, "lead", true, 1});
    sq::AudioItem cue;
    cue.start_ns = 300000000;
    cue.music = e.define_track(music);
    a::Snapshot state;
    state.name = "space";
    e.define_snapshot(state);
    sq::AudioItem snapshot;
    snapshot.start_ns = 400000000;
    snapshot.snapshot = state.name;
    std::string error;
    sq::AudioTrack track;
    JAGE_CHECK(track.prepare(e, {shot, cue, snapshot}, error));
    track.evaluate({0, 450000000, sq::Move::Preview});
    JAGE_CHECK(!track.voice(0).valid() && e.music().current() == 0 && e.active_snapshot().empty());
    track.evaluate({450000000, 1500000000, sq::Move::Skip});
    JAGE_CHECK(!track.voice(0).valid() && e.music().current() == cue.music && e.active_snapshot() == state.name);
}

JAGE_TEST(audio, a_group_follows_its_binding_and_a_bus_uses_the_key_kernel) {
    auto& e = start();
    a::SoundGroupDesc group;
    group.id = "steps";
    group.variations.push_back({sound().sound, 1, 1, 1, 1, 1});
    sq::AudioItem cue;
    cue.group = e.define_group(group);
    cue.end_ns = 1000000000;
    cue.positioned = true;
    sq::AudioTrack track;
    std::string error;
    JAGE_CHECK(track.prepare(e, {cue}, error));
    jage::tween::KeyTrack volume;
    const jage::tween::TrackKey keys[] = {{0, jage::tween::value(0)}, {1000000000, jage::tween::value(1)}};
    JAGE_CHECK(volume.assign(jage::schema::Kind::F32, keys));
    JAGE_CHECK(track.automate("master", std::move(volume)));
    track.evaluate({-1, 250000000}, 1, {1, 0, 0});
    e.frame(0.25);
    JAGE_CHECK(e.voice(track.voice(0)).group == cue.group && e.chain_authored(a::kMasterBus) == 0.25f);
    jage::test_alloc::start();
    track.evaluate({250000000, 500000000}, 1, {2, 0, 0});
    const auto allocations = jage::test_alloc::stop();
    JAGE_CHECK(allocations.thread_own_count == 0);
    JAGE_CHECK(e.voice(track.voice(0)).position.x == 2 && e.chain_authored(a::kMasterBus) == 0.5f);
    track.evaluate({500000000, 500000000, sq::Move::Stop});
    JAGE_CHECK(e.active_voices(cue.group) == 0 && e.chain_authored(a::kMasterBus) == 1);
}

JAGE_TEST(audio, master_clock_ignores_virtual_offline_and_null_voices) {
    a::VoiceState state;
    state.active = state.real = true;
    state.time = 0.75;
    JAGE_CHECK(sq::voice_time(state, 250000000, 100000000) == 900000000);
    state.virtualized = true;
    JAGE_CHECK(!sq::voice_time(state, 250000000, 0));
    for (const auto* device : {"offline", "null"}) {
        auto& e = start(device);
        auto cue = sound();
        cue.master = true;
        sq::AudioTrack track;
        std::string error;
        JAGE_CHECK(track.prepare(e, {cue}, error));
        track.evaluate({-1, 250000000});
        e.frame(0.1);
        JAGE_CHECK(e.active(track.voice(0)) && !track.master_time());
    }
}

JAGE_TEST(audio, drift_above_one_frame_is_corrected_and_a_pause_resumes_at_the_cursor) {
    auto& e = start();
    sq::AudioTrack track;
    std::string error;
    JAGE_CHECK(track.prepare(e, {sound()}, error));
    track.evaluate({-1, 250000000});
    e.frame(0.4);
    track.evaluate({500000000, 510000000});
    e.frame(0.01);
    JAGE_CHECK(std::abs(e.voice(track.voice(0)).time - 0.26) < 0.001);
    track.evaluate({510000000, 510000000}, 0);
    JAGE_CHECK(!e.active(track.voice(0)));
    track.evaluate({510000000, 520000000});
    e.frame(0.01);
    JAGE_CHECK(std::abs(e.voice(track.voice(0)).time - 0.27) < 0.001);
}

JAGE_TEST(audio, a_long_frame_keeps_a_voice_at_the_playhead_without_seeking_back) {
    auto& e = start();
    sq::AudioTrack track;
    std::string error;
    JAGE_CHECK(track.prepare(e, {sound()}, error));
    track.evaluate({-1, 250000000});
    e.frame(0.4);
    track.evaluate({350000000, 400000000});
    e.frame(0.01);
    JAGE_CHECK(std::abs(e.voice(track.voice(0)).time - 0.16) < 0.001);
    track.evaluate({400000000, 410000000});
    e.frame(0.01);
    JAGE_CHECK(std::abs(e.voice(track.voice(0)).time - 0.17) < 0.001);
}

JAGE_TEST(audio, a_backward_seek_undoes_the_music_and_snapshot_cues_it_passed) {
    auto& e = start();
    const auto shot = sound();
    a::MusicTrackDesc ambient, lift;
    ambient.id = "ambient";
    ambient.stems.push_back({shot.sound, "base", true, 1});
    lift.id = "lift";
    lift.stems.push_back({shot.sound, "lead", true, 1});
    const auto before = e.define_track(ambient);
    sq::AudioItem cue;
    cue.start_ns = 300000000;
    cue.music = e.define_track(lift);
    a::Snapshot calm, space;
    calm.name = "calm";
    space.name = "space";
    e.define_snapshot(calm);
    e.define_snapshot(space);
    e.music().play(before, 0);
    JAGE_CHECK(e.transition_to("calm", 0));
    sq::AudioItem snapshot;
    snapshot.start_ns = 400000000;
    snapshot.snapshot = "space";
    std::string error;
    sq::AudioTrack track;
    JAGE_CHECK(track.prepare(e, {cue, snapshot}, error));
    track.evaluate({0, 450000000});
    JAGE_CHECK(e.music().current() == cue.music && e.active_snapshot() == "space");
    track.evaluate({450000000, 350000000, sq::Move::Seek});
    JAGE_CHECK(e.music().current() == cue.music && e.active_snapshot() == "calm");
    track.evaluate({350000000, 100000000, sq::Move::Seek});
    JAGE_CHECK(e.music().current() == before && e.active_snapshot() == "calm");
    sq::AudioTrack other;
    JAGE_CHECK(e.transition_to("", 0) && e.active_snapshot().empty());
    JAGE_CHECK(other.prepare(e, {snapshot}, error));
    other.evaluate({0, 450000000});
    JAGE_CHECK(e.active_snapshot() == "space");
    other.evaluate({450000000, 0, sq::Move::Seek});
    JAGE_CHECK(e.active_snapshot().empty());
}

JAGE_TEST(audio, a_keyed_bus_restores_the_volume_it_found_at_its_first_write) {
    auto& e = start();
    sq::AudioTrack track;
    std::string error;
    JAGE_CHECK(track.prepare(e, {sound()}, error));
    jage::tween::KeyTrack volume;
    const jage::tween::TrackKey keys[] = {{0, jage::tween::value(0)}, {1000000000, jage::tween::value(1)}};
    JAGE_CHECK(volume.assign(jage::schema::Kind::F32, keys));
    JAGE_CHECK(track.automate("master", std::move(volume)));
    e.set_bus_volume(a::kMasterBus, 0.8f);
    track.evaluate({-1, 250000000});
    JAGE_CHECK(e.chain_authored(a::kMasterBus) == 0.25f);
    track.evaluate({250000000, 250000000, sq::Move::Stop});
    JAGE_CHECK(e.chain_authored(a::kMasterBus) == 0.8f);
}

JAGE_TEST(audio, project_tracks_resolve_clip_group_music_and_snapshot_by_manifest_id) {
    namespace j = jage::core::json;
    namespace assets = jage::assets;
    namespace p = jage::platform;
    auto& e = start();
    const jage::test::TempDir project("sequence-project-sound");
    JAGE_CHECK(p::create_directories(project.child("assets")));
    assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(48000, 0.2f);
    const auto wav = assets::encode_wav(pcm);
    JAGE_CHECK(p::write_file(project.child("assets/lift.wav"), wav));
    JAGE_CHECK(p::write_text(project.child("assets/step.soundgroup.json"), R"({"id":"step","variations":[{"clip":"lift.wav"}]})"));
    JAGE_CHECK(p::write_text(project.child("assets/theme.music.json"), R"({"id":"theme","stems":[{"id":"base","clip":"lift.wav"}]})"));
    JAGE_CHECK(p::write_text(project.child("assets/ship.mixer.json"), R"({"buses":[],"snapshots":[{"name":"launch","buses":[]}]})"));
    assets::Database database(project.path());
    JAGE_CHECK(database.open());
    database.scan();
    JAGE_CHECK(database.save_manifest());
    std::vector<std::string> issues;
    JAGE_CHECK(a::load_project_audio(project.path(), issues) == 3 && issues.empty());
    const auto id = [&](std::string_view path) {
        const auto* entry = database.manifest().find_path(path);
        return entry ? entry->id.str() : std::string{};
    };
    const j::Value track(j::Object{{"target", "ship"}, {"clips", j::Array{
        j::Object{{"start_ns", 0}, {"sound", id("lift.wav")}, {"master", true}},
        j::Object{{"start_ns", 1}, {"group", id("step.soundgroup.json")}},
        j::Object{{"start_ns", 2}, {"music", id("theme.music.json")}},
        j::Object{{"start_ns", 3}, {"snapshot", id("ship.mixer.json")}, {"name", "launch"}}}}});
    sq::AudioTrack prepared;
    std::string error;
    const auto ok = prepared.prepare_document(e, &database, track, true, error);
    jage::test::check(ok, error);
    if (!ok) return;
    const auto until = p::monotonic_ns() + 10'000'000'000LL;
    while (prepared.pending() && p::monotonic_ns() < until) p::sleep_ns(1'000'000);
    JAGE_CHECK(!prepared.pending());
    prepared.evaluate({-1, 10000000}, 1, {0, 3, 0});
    e.frame(0.01);
    JAGE_CHECK(e.voice(prepared.voice(0)).position.y == 3 && e.voice(prepared.voice(1)).group == e.find_group("step"));
    JAGE_CHECK(e.music().current() == e.find_track("theme") && e.active_snapshot() == "launch");
    auto bad = track;
    bad.find("clips")->as_array().front().set("sound", "0000000000000001");
    JAGE_CHECK(!prepared.prepare_document(e, &database, bad, true, error));
    JAGE_CHECK(e.active(prepared.voice(0)));
    // bug: a group whose clip still loaded had no length, and the whole track was refused
    prepared.evaluate({1500000000, 1500000000, sq::Move::Seek});
    JAGE_CHECK(!prepared.voice(0).valid() && !prepared.voice(1).valid());
    prepared.stop();
    auto authored = track;
    authored.set("id", 1);
    authored.set("type", "audio");
    const j::Value root(j::Object{{"format", "jage-sequence"}, {"version", 1}, {"time", "audio"}, {"duration_ns", 1000000000},
        {"frame_rate", 30}, {"bindings", j::Array{j::Object{{"name", "ship"}, {"kind", "runtime"}}}}, {"tracks", j::Array{authored}}});
    sq::Document doc;
    JAGE_CHECK(sq::load_document(j::write(root), "music.sequence.json", doc, error) && doc.issues.empty());
    jage::scripting::bindings::bind_assets(&database);
    struct Unbind { ~Unbind() { jage::scripting::bindings::bind_assets(nullptr); } } unbind;
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 30);
    auto& stage = sq::Stage::of(world);
    sq::Settings settings;
    settings.bindings.push_back({"ship", world.create<jage::scene::Transform>()});
    const auto handle = stage.play(doc, std::move(settings));
    stage.advance(10000000, 10000000);
    e.frame(0.01);
    JAGE_CHECK(stage.time(handle) == 10000000 && e.active_voices(e.find_group("step")) == 1);
    JAGE_CHECK(stage.pause(handle, true) && e.active_voices(e.find_group("step")) == 0);
    JAGE_CHECK(stage.pause(handle, false));
    stage.advance(10000000, 10000000);
    JAGE_CHECK(e.active_voices(e.find_group("step")) == 1);
    JAGE_CHECK(stage.skip(handle) && e.active_voices(e.find_group("step")) == 0);
}

JAGE_TEST(audio, presentation_binds_the_bus_clock_and_skip_through_the_player) {
    auto& engine = start();
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 30);
    auto& stage = sq::Stage::of(world);
    constexpr auto bytes = R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,"time":"audio",
        "tracks":[{"id":1,"type":"audio","bus":"master","keys":[{"t":0,"v":0},{"t":1000000000,"v":1}]}]})";
    sq::Document doc;
    std::string error;
    JAGE_CHECK(sq::load_document(bytes, "volume.sequence.json", doc, error) && doc.issues.empty());
    const auto handle = stage.play(doc);
    JAGE_CHECK(handle.valid() && engine.chain_authored(a::kMasterBus) == 0);
    stage.advance(250000000, 250000000);
    JAGE_CHECK(stage.time(handle) == 250000000 && engine.chain_authored(a::kMasterBus) == 0.25f);
    JAGE_CHECK(stage.pause(handle, true));
    stage.advance(250000000, 250000000);
    JAGE_CHECK(engine.chain_authored(a::kMasterBus) == 0.25f);
    JAGE_CHECK(stage.seek(handle, 500000000) && engine.chain_authored(a::kMasterBus) == 0.5f);
    JAGE_CHECK(stage.skip(handle) && engine.chain_authored(a::kMasterBus) == 1);
    JAGE_CHECK(stage.stop(handle));
}

JAGE_TEST(audio, ambiguous_cues_and_invalid_sound_options_name_the_track) {
    constexpr auto bytes = R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,"tracks":[
        {"id":1,"type":"audio","clips":[{"start_ns":0,"sound":"1000000000000001","music":"1000000000000002"}]},
        {"id":2,"type":"audio","clips":[{"start_ns":1,"group":"1000000000000002","offset_ns":-1}]},
        {"id":3,"type":"audio","clips":[{"start_ns":2,"snapshot":"1000000000000003"}]}]})";
    sq::Document doc;
    std::string error;
    JAGE_CHECK(sq::load_document(bytes, "bad.sequence.json", doc, error) && doc.tracks.empty() && doc.issues.size() == 3);
}

int main(int argc, char** argv) {
    const auto code = jage::test::run(argc, argv);
    a::engine().stop();
    return code;
}
