#include "jage/sequencer/audio.hpp"

#include <algorithm>
#include <cmath>

#include "jage/assets/assets.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"

namespace jage::sequencer {
namespace {

double seconds(std::int64_t ns) { return static_cast<double>(ns) / 1000000000.0; }

// Seconds of a sound; none while its clip still loads.
std::optional<double> length(const audio::ClipRef& sound) {
    if (!sound) return 0;
    if (audio::clip_state(*sound) == audio::ClipState::Pending) return {};
    const auto made = audio::settled_clip(sound);
    return made ? audio::clip_info(*made).seconds() : 0;
}

std::optional<double> length(const audio::Engine& engine, const AudioItem& item) {
    const auto* group = item.group ? engine.group(item.group) : nullptr;
    if (!group) return length(item.sound);
    double longest = 0;
    for (const auto& variation : group->variations) {
        const auto one = length(variation.clip);
        if (!one) return {};
        longest = std::max(longest, *one);
    }
    return longest;
}

// Ends the item with its sound; false for an offset outside it.
bool end_with_sound(AudioItem& item, double duration) {
    const auto remaining = (duration - seconds(item.offset_ns)) * 1.0e9;
    if (!(remaining >= 1)) return false;
    if (remaining < static_cast<double>(INT64_MAX - item.start_ns))
        item.end_ns = std::min(item.end_ns, item.start_ns + core::saturate_cast<std::int64_t>(std::round(remaining)));
    return true;
}

}  // namespace

std::optional<std::int64_t> voice_time(const audio::VoiceState& voice, std::int64_t start_ns, std::int64_t offset_ns) {
    if (!voice.active || !voice.real || voice.virtualized || !std::isfinite(voice.time) || voice.time < 0 ||
        start_ns < 0 || offset_ns < 0 || voice.time * 1.0e9 >= static_cast<double>(INT64_MAX)) return {};
    const auto elapsed = core::saturate_cast<std::int64_t>(std::round(voice.time * 1.0e9)) - offset_ns;
    if (elapsed < 0 || start_ns > INT64_MAX - elapsed) return {};
    return start_ns + elapsed;
}

AudioTrack::~AudioTrack() { stop(); }

bool AudioTrack::prepare(audio::Engine& engine, std::vector<AudioItem> items, std::string& error) {
    if (!engine.running() && !engine.opening()) { error = "Audio device is not running"; return false; }
    std::stable_sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.start_ns < b.start_ns; });
    std::optional<std::size_t> master;
    const auto snapshots = engine.snapshots();
    for (std::size_t i = 0; i < items.size(); ++i) {
        auto& item = items[i];
        const int kinds = (item.sound ? 1 : 0) + (item.group ? 1 : 0) + (item.music ? 1 : 0) + (item.snapshot.empty() ? 0 : 1);
        if (kinds != 1 || item.start_ns < 0 || item.end_ns <= item.start_ns || item.offset_ns < 0 ||
            !std::isfinite(item.volume) || item.volume < 0 || !std::isfinite(item.fade) || item.fade < 0) {
            error = "Invalid audio clip " + std::to_string(i);
            return false;
        }
        if (item.master) {
            if (master || !(item.sound || item.group)) { error = "Expected one master sound"; return false; }
            master = i;
        }
        if (item.music && !engine.track(item.music)) { error = "Unknown music track"; return false; }
        if (!item.snapshot.empty() && std::ranges::find(snapshots, item.snapshot) == snapshots.end()) {
            error = "Unknown mixer snapshot " + item.snapshot;
            return false;
        }
        if (item.group) {
            const auto* group = engine.group(item.group);
            if (!group) { error = "Unknown sound group"; return false; }
            item.params = group->params;
        }
        if (item.group || item.sound) {
            if (engine.find_bus(item.params.bus) == UINT32_MAX) { error = "Unknown bus " + item.params.bus; return false; }
            item.params.spatial = item.positioned ? audio::SpatialMode::ThreeD : audio::SpatialMode::TwoD;
            if (!item.params.loop) {
                const auto duration = length(engine, item);
                if (duration && !end_with_sound(item, *duration)) { error = "Audio offset outside the sound"; return false; }
            }
        }
    }
    stop();
    engine_ = &engine;
    const auto backend = engine.opening() ? engine.desc().device : engine.device_info().backend;
    realtime_ = backend != "offline" && backend != "null";
    cues_.clear();
    cues_.reserve(items.size());
    for (auto& item : items) cues_.push_back(Cue{std::move(item)});
    master_ = master;
    bus_.reset();
    return true;
}

namespace {
using core::json::Value;

const Value& field(const Value& object, std::string_view key) {
    static const Value absent;
    const auto* v = object.find(key);
    return v ? *v : absent;
}

bool resolve_item(audio::Engine& engine, assets::Database& db, const Value& clip, AudioItem& item, std::string& error) {
    std::string_view key;
    for (std::string_view name : {"sound", "clip", "group", "music", "snapshot"}) {
        if (!clip.find(name)) continue;
        if (!key.empty()) { error = "An audio clip names more than one asset"; return false; }
        key = name;
    }
    const auto id = assets::AssetId::parse(field(clip, key).as_string());
    const auto record = db.lookup(id);
    if (!id.valid() || !record) { error = "Missing audio asset " + id.str(); return false; }
    if (key == "sound" || key == "clip") {
        item.sound = core::on_frame_thread() ? audio::load_clip_asset_async(db.root(), id.value, engine.desc().clips)
                                            : audio::load_clip_asset(db.root(), id.value, engine.desc().clips, error);
        return item.sound != nullptr;
    }
    const auto suffix = key == "group" ? ".soundgroup.json" : key == "music" ? ".music.json" : ".mixer.json";
    std::vector<std::uint8_t> bytes;
    Value source;
    core::json::ParseError parse_error;
    if (!record->path.ends_with(suffix) || !platform::read_file_bounded(db.checked_file(record->path), 16 * 1024 * 1024, bytes) ||
        bytes.empty() || !core::json::parse(platform::without_utf8_bom(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())), source, parse_error)) {
        error = "Expected an audio document " + std::string(suffix) + " at " + record->path;
        return false;
    }
    const auto& name = field(source, "id").as_string();
    if (key == "group") item.group = engine.find_group(name);
    else if (key == "music") item.music = engine.find_track(name);
    else {
        item.snapshot = field(clip, "name").as_string();
        const auto& snapshots = field(source, "snapshots").as_array();
        if (item.snapshot.empty() || !std::ranges::any_of(snapshots, [&](const Value& v) { return field(v, "name").as_string() == item.snapshot; })) {
            error = "Missing snapshot " + item.snapshot + " in " + record->path;
            return false;
        }
    }
    if (!item.group && !item.music && item.snapshot.empty()) { error = "Unknown audio cue " + name; return false; }
    return true;
}
}  // namespace

bool AudioTrack::prepare_document(audio::Engine& engine, assets::Database* db, const Value& track, bool audio_clock, std::string& error) {
    std::vector<AudioItem> items;
    const auto& clips = field(track, "clips").as_array();
    items.reserve(clips.size());
    for (const auto& clip : clips) {
        AudioItem item;
        if (!db) { error = "Audio clips need a project asset database"; return false; }
        if (!resolve_item(engine, *db, clip, item, error)) return false;
        item.start_ns = field(clip, "start_ns").as_int();
        if (clip.find("end_ns")) item.end_ns = field(clip, "end_ns").as_int();
        item.offset_ns = field(clip, "offset_ns").as_int();
        item.fade = static_cast<float>(seconds(field(clip, "fade_ns").as_int()));
        if (clip.find("volume")) item.volume = static_cast<float>(field(clip, "volume").as_double());
        item.master = audio_clock && field(clip, "master").as_bool();
        item.positioned = track.find("target") != nullptr;
        item.params.bus = field(track, "bus").as_string();
        items.push_back(std::move(item));
    }
    return prepare(engine, std::move(items), error);
}

bool AudioTrack::automate(std::string_view bus, tween::KeyTrack volume) {
    if (!engine_ || volume.keys().empty() || volume.kind() != schema::Kind::F32) return false;
    const auto id = engine_->find_bus(bus);
    if (id == UINT32_MAX) return false;
    const auto buses = engine_->buses();
    const auto it = std::ranges::find(buses, bus.empty() ? "master" : bus, &audio::BusState::id);
    if (it == buses.end()) return false;
    bus_name_ = it->id;
    bus_ = id;
    volume_ = std::move(volume);
    return true;
}

audio::VoiceHandle AudioTrack::voice(std::size_t index) const {
    return index < cues_.size() ? cues_[index].voice : audio::VoiceHandle{};
}

std::optional<std::int64_t> AudioTrack::master_time() const {
    if (!realtime_ || !master_ || paused_) return {};
    const auto& cue = cues_[*master_];
    return voice_time(engine_->voice(cue.voice), cue.item.start_ns, cue.item.offset_ns);
}

void AudioTrack::silence() {
    for (auto& cue : cues_) {
        if (cue.voice.valid()) engine_->stop(cue.voice);
        cue.voice = {};
    }
}

bool AudioTrack::pending() const {
    if (!engine_) return false;
    const auto loading = [](const audio::ClipRef& clip) {
        return clip && audio::clip_state(*clip) == audio::ClipState::Pending;
    };
    for (const auto& cue : cues_) {
        if (loading(cue.item.sound)) return true;
        if (const auto* group = cue.item.group ? engine_->group(cue.item.group) : nullptr)
            for (const auto& variation : group->variations) if (loading(variation.clip)) return true;
        if (const auto* music = cue.item.music ? engine_->track(cue.item.music) : nullptr)
            for (const auto& stem : music->stems) if (loading(stem.clip)) return true;
    }
    return false;
}

void AudioTrack::suspend() {
    if (engine_) silence();
    paused_ = true;
}

void AudioTrack::pause_preview() {
    if (music_ && music_before_) engine_->music().play(*music_before_, 0);
    if (snapshot_ && snapshot_before_) (void)engine_->transition_to(*snapshot_before_, 0);
    stop();
    paused_ = true;
}

void AudioTrack::stop() {
    if (!engine_) return;
    silence();
    if (wrote_volume_) engine_->set_bus_volume(*bus_, previous_);
    wrote_volume_ = paused_ = false;
    music_ = snapshot_ = nullptr;
    music_before_.reset();
    snapshot_before_.reset();
}

void AudioTrack::play(Cue& cue, Interval move, double rate, audio::Vec3 position) {
    if (!cue.measured) {
        if (cue.item.params.loop) cue.measured = true;
        else if (const auto duration = length(*engine_, cue.item)) {
            cue.measured = true;
            if (!end_with_sound(cue.item, *duration)) cue.item.end_ns = cue.item.start_ns;
        }
    }
    const auto& item = cue.item;
    const bool seek = move.mode == Move::Seek;
    const auto base = seek ? move.to_ns : std::max<std::int64_t>(0, move.from_ns);
    const bool edge = move.from_ns < item.start_ns && item.start_ns <= move.to_ns;
    if (move.mode == Move::Skip || move.to_ns < item.start_ns || base >= item.end_ns) {
        if (cue.voice.valid()) engine_->stop(cue.voice);
        cue.voice = {};
        return;
    }
    const double offset = seconds(item.offset_ns) + seconds(std::max<std::int64_t>(0, base - item.start_ns));
    const double now = seconds(item.offset_ns) + seconds(std::max<std::int64_t>(0, move.to_ns - item.start_ns));
    const auto pitch = static_cast<float>(std::clamp(rate, 0.01, 100.0));
    const auto state = engine_->voice(cue.voice);
    if (state.active && !edge) {
        if (item.positioned) engine_->set_position(cue.voice, position);
        if (pitch != cue.pitch) engine_->set_pitch_scale(cue.voice, pitch);
        const bool drifted = state.time < std::min(offset, now) - 1.0 / 30.0 || state.time > std::max(offset, now) + 1.0 / 30.0;
        if (seek || (!master_ && drifted)) engine_->seek(cue.voice, realtime_ ? now : offset);
    } else if (seek || edge || paused_ || (base == 0 && !cue.voice.valid() && item.start_ns == 0)) {
        if (state.active) engine_->stop(cue.voice);
        audio::PlayOptions options;
        if (item.positioned) options.position = position;
        options.volume_scale = item.volume;
        options.pitch_scale = pitch;
        options.delay = seconds(std::max<std::int64_t>(0, item.start_ns - base)) / rate;
        options.start_time = offset;
        if (item.group) {
            cue.voice = engine_->play(item.group, options);
            if (cue.voice.valid()) engine_->set_params(cue.voice, item.params);
        } else cue.voice = engine_->play(item.sound, item.params, options);
    }
    cue.pitch = pitch;
}

void AudioTrack::evaluate(Interval move, double rate, audio::Vec3 position) {
    JAGE_PROFILE_ZONE("sequencer.audio", "sequencer");
    if (!engine_) return;
    if (move.mode == Move::Stop || move.mode == Move::Preview) { stop(); return; }
    if (move.mode == Move::Play && (!(rate > 0) || !std::isfinite(rate) || move.to_ns < move.from_ns)) {
        suspend();
        return;
    }
    if (bus_) {
        if (!wrote_volume_) {
            const auto buses = engine_->buses();
            const auto it = std::ranges::find(buses, bus_name_, &audio::BusState::id);
            previous_ = it != buses.end() ? it->volume : 1;
        }
        const double gain = tween::sample(volume_, move.to_ns).v[0];
        engine_->set_bus_volume(*bus_, static_cast<float>(std::clamp(gain, 0.0, 100.0)));
        wrote_volume_ = true;
    }
    if (move.mode == Move::Seek && (!(rate > 0) || !std::isfinite(rate))) { suspend(); return; }
    const Cue* music = nullptr;
    const Cue* snapshot = nullptr;
    for (auto& cue : cues_) {
        if (cue.item.sound || cue.item.group) play(cue, move, rate, position);
        else if (cue.item.start_ns <= move.to_ns) {
            if (cue.item.music) music = &cue;
            else snapshot = &cue;
        }
    }
    const bool forward = move.mode == Move::Play;
    if (music && !music_before_) music_before_ = engine_->music().current();
    if (snapshot && !snapshot_before_) snapshot_before_ = engine_->active_snapshot();
    if (music && music != music_) engine_->music().play(music->item.music, forward ? music->item.fade : 0);
    else if (!music && music_ && music_before_) engine_->music().play(*music_before_, 0);
    if (snapshot && snapshot != snapshot_) (void)engine_->transition_to(snapshot->item.snapshot, forward ? snapshot->item.fade : 0);
    else if (!snapshot && snapshot_ && snapshot_before_) (void)engine_->transition_to(*snapshot_before_, 0);
    music_ = music;
    snapshot_ = snapshot;
    paused_ = false;
}

}  // namespace jage::sequencer
