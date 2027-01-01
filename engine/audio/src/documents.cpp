// The audio documents: mixers (buses, ducking, snapshots), sound groups and music tracks as JSON, and a project's audio set-up.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "director.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/window.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"

namespace jage::audio {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kAudioKeys[] = {"sample_rate", "dsp_buffer_size", "real_voices", "virtual_voices", "binaural", "reverb_slots", "surface_events_per_frame", "sliding_pairs", "contact_log", "portal_depth", "path_updates_per_frame", "move_threshold", "convolution", "speaker_layout", "object_audio"};
JAGE_SETTINGS_SECTION("audio", kAudioKeys);
// the keys a quality tier sets for audio (manual 30, "Convolution reverb"); the renderer leaves them to audio
constexpr std::string_view kAudioTierKeys[] = {"audio.convolution", "audio.reverb_slots"};
JAGE_TIER_KEYS("audio", kAudioTierKeys);

double num(const Value& v, std::string_view key, double fallback) {
    const Value* x = v.find(key);
    return x != nullptr && x->is_number() ? x->as_double() : fallback;
}
bool flag(const Value& v, std::string_view key, bool fallback) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == core::json::Type::Bool ? x->as_bool() : fallback;
}
std::string text(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == core::json::Type::String ? x->as_string() : std::string();
}
float f(double d) { return static_cast<float>(d); }

std::mutex& clip_mutex() { static auto* m = new std::mutex(); return *m; }
std::map<std::string, std::weak_ptr<const Clip>>& clip_cache() { static auto* c = new std::map<std::string, std::weak_ptr<const Clip>>(); return *c; }

// a clip named by asset id (16 hex digits) or by its path under assets/, shared while anything holds it
ClipRef project_clip(std::string_view project, std::string_view ref, const ClipPolicy& policy, std::string& error) {
    if (ref.empty()) { error = "missing clip reference"; return nullptr; }
    if (ref.starts_with("handle:")) {
        ClipRef c = clip_handle(std::strtoull(std::string(ref.substr(7)).c_str(), nullptr, 10));
        if (c == nullptr) error = "no clip handle " + std::string(ref.substr(7));
        return c;
    }
    const std::string key = std::string(project) + (policy.keep_in_memory ? "|resident|" : "|") + std::string(ref);
    {
        const std::lock_guard lock(clip_mutex());
        if (const auto it = clip_cache().find(key); it != clip_cache().end()) {
            if (ClipRef c = it->second.lock(); c != nullptr && clip_state(*c) != ClipState::Failed) return c;
        }
    }
    ClipRef clip;
    const assets::AssetId id = assets::AssetId::parse(ref);
    if (id.value != 0) {
        clip = load_clip_asset_async(project, id.value, policy);
        if (clip == nullptr) error = "no project bound";
    } else {
        if (std::string file; project_asset_file(project, ref, file, error)) clip = load_clip_file_async(file, policy);
    }
    if (clip == nullptr) return nullptr;
    if (id.value != 0) const_cast<Clip&>(*clip).info.asset = id.value;
    const std::lock_guard lock(clip_mutex());
    clip_cache()[key] = clip;
    return clip;
}

struct Handles {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, ClipRef> clips;
    std::unordered_map<std::uint64_t, std::uint64_t> runtime;  // runtime clip id to its handle
    std::uint64_t next = 1;
    std::uint64_t made = 0;  // clips made in code since the run began
    std::string project;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::string cache_dir;
    std::shared_ptr<assets::DerivationCache> cache;
};
Handles& handles() { static auto* h = new Handles(); return *h; }

std::string clip_ref(const ClipRef& c) {
    if (c == nullptr) return {};
    return c->info.asset != 0 ? assets::AssetId{c->info.asset}.str() : c->info.name;
}

const char* rolloff_name(Rolloff r) { return r == Rolloff::Linear ? "Linear" : r == Rolloff::Custom ? "Custom" : "Logarithmic"; }
Rolloff rolloff_of(std::string_view s) { return s == "Linear" ? Rolloff::Linear : s == "Custom" ? Rolloff::Custom : Rolloff::Logarithmic; }
}  // namespace

ClipRef load_clip_ref(std::string_view project, std::string_view ref, const ClipPolicy& policy, std::string& error) { return project_clip(project, ref, policy, error); }

std::uint64_t add_clip_handle(ClipRef clip) {
    if (clip == nullptr) return 0;
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    const std::uint64_t id = h.next++;
    if (clip->info.asset == 0 && clip->info.runtime_id == 0) {
        // the renderer's model for assets made in code; a taken id steps the ordinal on
        std::uint64_t rid = 0;
        do rid = core::runtime_asset_id("audio-clip", clip->info.name, ++h.made);
        while (h.runtime.contains(rid));
        const_cast<Clip&>(*clip).info.runtime_id = rid;
    }
    if (clip->info.runtime_id != 0) h.runtime[clip->info.runtime_id] = id;
    h.clips[id] = std::move(clip);
    return id;
}
ClipRef clip_handle(std::uint64_t handle) {
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    const auto it = h.clips.find(handle);
    if (it == h.clips.end()) return nullptr;
    // a clip that was still being made: the handle names the made one from its first read on
    if (it->second->pending != nullptr)
        if (ClipRef made = settled_clip(it->second); made != nullptr) it->second = std::move(made);
    return it->second;
}
ClipRef runtime_clip(std::uint64_t id) {
    if (id == 0) return nullptr;
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    const auto r = h.runtime.find(id);
    if (r == h.runtime.end()) return nullptr;
    const auto it = h.clips.find(r->second);
    return it != h.clips.end() ? it->second : nullptr;
}
void release_clip_handle(std::uint64_t handle) {
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    const auto it = h.clips.find(handle);
    if (it == h.clips.end()) return;
    if (const auto r = h.runtime.find(it->second->info.runtime_id); r != h.runtime.end() && r->second == handle) h.runtime.erase(r);
    h.clips.erase(it);
}
void replace_clip_handle(std::uint64_t handle, ClipRef clip) {
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    h.clips[handle] = std::move(clip);
}
void set_project_folder(std::string_view folder) {
    {
        Handles& h = handles();
        const std::lock_guard lock(h.mutex);
        h.clips.clear();
        h.runtime.clear();
        h.next = 1;
        h.made = 0;
    }
    set_project(folder);
}
void set_project(std::string_view folder) {
    {
        Handles& h = handles();
        const std::lock_guard lock(h.mutex);
        h.project = std::string(folder);
        h.root.reset();
        h.cache.reset();
        h.cache_dir.clear();
    }
    {
        const std::lock_guard lock(clip_mutex());
        clip_cache().clear();
    }
    clear_clip_prewarm();
}
void prepare_source_cache(std::string_view project, std::string dir) {
    auto cache = std::make_shared<assets::DerivationCache>(dir);
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    if (h.project != project) return;
    h.cache_dir = std::move(dir);
    h.cache = std::move(cache);
}
std::shared_ptr<assets::DerivationCache> source_cache(std::string_view dir) {
    Handles& h = handles();
    {
        const std::lock_guard lock(h.mutex);
        if (h.cache != nullptr && h.cache_dir == dir && !h.cache->closed()) return h.cache;
    }
    return std::make_shared<assets::DerivationCache>(dir);
}
void set_project_root(std::shared_ptr<const platform::ResolvedRoot> root) {
    set_project_folder(root != nullptr ? std::string_view(root->as_given()) : std::string_view());
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    h.root = std::move(root);
}
std::shared_ptr<const platform::ResolvedRoot> project_root() {
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    return h.root;
}
std::string project_folder() {
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    return h.project.empty() ? platform::data_path() : h.project;
}
std::string bound_project_folder() {
    Handles& h = handles();
    const std::lock_guard lock(h.mutex);
    return h.project;
}

bool params_from_json(const Value& doc, PlaybackParams& p, std::string& error) {
    if (doc.type() != core::json::Type::Object) { error = "playback parameters: not an object"; return false; }
    p.bus = text(doc, "bus");
    p.loop = flag(doc, "loop", p.loop);
    const std::string spatial = text(doc, "spatial");
    if (!spatial.empty()) p.spatial = spatial == "TwoD" ? SpatialMode::TwoD : SpatialMode::ThreeD;
    p.spatial_blend = f(num(doc, "spatial_blend", p.spatial == SpatialMode::TwoD ? 0 : 1));
    p.priority = static_cast<int>(std::clamp(num(doc, "priority", p.priority), 0.0, 256.0));
    p.min_distance = f(std::max(0.01, num(doc, "min_distance", static_cast<double>(p.min_distance))));
    p.max_distance = f(std::max(0.02, num(doc, "max_distance", static_cast<double>(p.max_distance))));
    const std::string r = text(doc, "rolloff");
    if (!r.empty()) p.rolloff = rolloff_of(r);
    p.curve.clear();
    if (const Value* c = doc.find("curve"); c != nullptr && c->type() == core::json::Type::Array)
        for (const Value& k : c->as_array()) p.curve.push_back(CurvePoint{f(num(k, "distance", 0)), f(num(k, "gain", 1))});
    p.doppler = f(std::clamp(num(doc, "doppler", static_cast<double>(p.doppler)), 0.0, 5.0));
    p.spread = f(std::clamp(num(doc, "spread", static_cast<double>(p.spread)), 0.0, 360.0));
    p.stereo_pan = f(std::clamp(num(doc, "stereo_pan", static_cast<double>(p.stereo_pan)), -1.0, 1.0));
    p.reverb_send = f(std::clamp(num(doc, "reverb_send", static_cast<double>(p.reverb_send)), 0.0, 1.1));
    p.occludable = flag(doc, "occludable", p.occludable);
    p.occluded_lowpass_hz = f(num(doc, "occluded_lowpass_hz", static_cast<double>(p.occluded_lowpass_hz)));
    p.occluded_volume = f(std::clamp(num(doc, "occluded_volume", static_cast<double>(p.occluded_volume)), 0.0, 1.0));
    p.ignore_pause = flag(doc, "ignore_pause", p.ignore_pause);
    return true;
}

bool group_from_json(const Value& doc, std::string_view project, const ClipPolicy& policy, SoundGroupDesc& g, std::string& error) {
    if (doc.type() != core::json::Type::Object) { error = "sound group: not an object"; return false; }
    if (core::newer_format(doc, "jage-sound-group", error)) { error = "sound group " + text(doc, "id") + ": " + error; return false; }
    g = SoundGroupDesc{};
    g.id = text(doc, "id");
    if (g.id.empty()) { error = "sound group: no id"; return false; }
    if (!params_from_json(doc, g.params, error)) return false;
    if (const Value* db = doc.find("loudness_db")) {
        if (!db->is_number() || !(db->as_double() >= -160 && db->as_double() <= 160)) {
            error = "sound group " + g.id + ": loudness_db must be a number from -160 to 160";
            return false;
        }
        g.loudness_db = f(db->as_double());
    }
    g.min_retrigger = f(std::max(0.0, num(doc, "min_retrigger", 0)));
    g.voice_limit = static_cast<int>(std::max(1.0, num(doc, "voice_limit", 8)));
    const std::string st = text(doc, "stealing");
    g.stealing = st == "Quietest" ? VoiceStealing::Quietest : st == "None" ? VoiceStealing::None : VoiceStealing::Oldest;
    for (const auto& [key, curve] : {std::pair{"volume_curve", &g.volume_curve}, std::pair{"pitch_curve", &g.pitch_curve}}) {
        const Value* c = doc.find(key);
        if (c == nullptr || c->type() == core::json::Type::Null) continue;
        std::string e;
        if (!curve_from_json(*c, *curve, e)) { error = "sound group " + g.id + ": " + key + ": " + e; return false; }
    }
    if (const Value* vs = doc.find("variations"); vs != nullptr && vs->type() == core::json::Type::Array) {
        for (const Value& v : vs->as_array()) {
            Variation var;
            const std::string ref = text(v, "clip");
            if (!ref.empty()) {
                std::string e;
                var.clip = project_clip(project, ref, policy, e);
                if (var.clip == nullptr) { error = "sound group " + g.id + ": " + e; return false; }
            }
            var.weight = f(std::max(0.0, num(v, "weight", 1)));
            if (const Value* pr = v.find("pitch"); pr != nullptr && pr->type() == core::json::Type::Array && pr->as_array().size() == 2) { var.pitch_min = f(pr->as_array()[0].as_double()); var.pitch_max = f(pr->as_array()[1].as_double()); }
            if (const Value* vr = v.find("volume"); vr != nullptr && vr->type() == core::json::Type::Array && vr->as_array().size() == 2) { var.volume_min = f(vr->as_array()[0].as_double()); var.volume_max = f(vr->as_array()[1].as_double()); }
            g.variations.push_back(std::move(var));
        }
    }
    return true;
}

Value group_to_json(const SoundGroupDesc& g) {
    Object o;
    o.emplace_back("format", "jage-sound-group");
    o.emplace_back("version", 1);
    o.emplace_back("id", g.id);
    o.emplace_back("bus", g.params.bus);
    if (g.loudness_db) o.emplace_back("loudness_db", static_cast<double>(*g.loudness_db));
    Array vars;
    for (const Variation& v : g.variations) {
        Object x;
        x.emplace_back("clip", clip_ref(v.clip));
        x.emplace_back("weight", static_cast<double>(v.weight));
        x.emplace_back("pitch", Array{Value(static_cast<double>(v.pitch_min)), Value(static_cast<double>(v.pitch_max))});
        x.emplace_back("volume", Array{Value(static_cast<double>(v.volume_min)), Value(static_cast<double>(v.volume_max))});
        vars.emplace_back(std::move(x));
    }
    o.emplace_back("variations", std::move(vars));
    o.emplace_back("loop", g.params.loop);
    o.emplace_back("spatial", g.params.spatial == SpatialMode::TwoD ? "TwoD" : "ThreeD");
    o.emplace_back("spatial_blend", static_cast<double>(g.params.spatial_blend));
    o.emplace_back("priority", g.params.priority);
    o.emplace_back("min_retrigger", static_cast<double>(g.min_retrigger));
    o.emplace_back("min_distance", static_cast<double>(g.params.min_distance));
    o.emplace_back("max_distance", static_cast<double>(g.params.max_distance));
    o.emplace_back("rolloff", rolloff_name(g.params.rolloff));
    o.emplace_back("doppler", static_cast<double>(g.params.doppler));
    o.emplace_back("spread", static_cast<double>(g.params.spread));
    o.emplace_back("voice_limit", g.voice_limit);
    o.emplace_back("stealing", g.stealing == VoiceStealing::Quietest ? "Quietest" : g.stealing == VoiceStealing::None ? "None" : "Oldest");
    o.emplace_back("occludable", g.params.occludable);
    o.emplace_back("occluded_lowpass_hz", static_cast<double>(g.params.occluded_lowpass_hz));
    o.emplace_back("occluded_volume", static_cast<double>(g.params.occluded_volume));
    o.emplace_back("reverb_send", static_cast<double>(g.params.reverb_send));
    if (g.volume_curve.bound()) o.emplace_back("volume_curve", curve_to_json(g.volume_curve));
    if (g.pitch_curve.bound()) o.emplace_back("pitch_curve", curve_to_json(g.pitch_curve));
    return Value(std::move(o));
}

bool track_from_json(const Value& doc, std::string_view project, const ClipPolicy& policy, MusicTrackDesc& t, std::string& error) {
    if (doc.type() != core::json::Type::Object) { error = "music track: not an object"; return false; }
    if (core::newer_format(doc, "jage-music-track", error)) { error = "music track " + text(doc, "id") + ": " + error; return false; }
    t = MusicTrackDesc{};
    t.id = text(doc, "id");
    t.bus = text(doc, "bus");
    if (const Value* ss = doc.find("stems"); ss != nullptr && ss->type() == core::json::Type::Array) {
        for (const Value& s : ss->as_array()) {
            Stem stem;
            stem.id = text(s, "id");
            stem.start_audible = flag(s, "start_audible", true);
            stem.volume = f(std::clamp(num(s, "volume", 1), 0.0, 1.0));
            std::string e;
            if (const Value* c = s.find("volume_curve"); c != nullptr && !curve_from_json(*c, stem.volume_curve, e)) { error = "music track " + t.id + ": stem " + stem.id + ": volume_curve: " + e; return false; }
            stem.clip = project_clip(project, text(s, "clip"), policy, e);
            if (stem.clip == nullptr) { error = "music track " + t.id + ": " + e; return false; }
            t.stems.push_back(std::move(stem));
        }
    }
    t.offset = num(doc, "offset", 0);
    if (const Value* ts = doc.find("tempo"); ts != nullptr && ts->type() == core::json::Type::Array)
        for (const Value& c : ts->as_array()) t.tempo.push_back({static_cast<int>(std::clamp(num(c, "bar", 1), 0.0, 1e6)), num(c, "bpm", 120), static_cast<int>(std::clamp(num(c, "beats", 4), 0.0, 1e3))});
    if (const Value* ms = doc.find("markers"); ms != nullptr && ms->type() == core::json::Type::Array)
        for (const Value& m : ms->as_array()) t.markers.push_back({text(m, "name"), static_cast<int>(std::clamp(num(m, "bar", 0), -1.0, 1e6)), num(m, "beat", 1), num(m, "seconds", 0)});
    return check_music_time(t, error);
}

Value track_to_json(const MusicTrackDesc& t) {
    Object o;
    o.emplace_back("format", "jage-music-track");
    o.emplace_back("version", 1);
    o.emplace_back("id", t.id);
    o.emplace_back("bus", t.bus);
    Array stems;
    for (const Stem& s : t.stems) {
        Object x;
        x.emplace_back("id", s.id);
        x.emplace_back("clip", clip_ref(s.clip));
        x.emplace_back("start_audible", s.start_audible);
        x.emplace_back("volume", static_cast<double>(s.volume));
        if (s.volume_curve.bound()) x.emplace_back("volume_curve", curve_to_json(s.volume_curve));
        stems.emplace_back(std::move(x));
    }
    o.emplace_back("stems", std::move(stems));
    if (!t.tempo.empty()) {
        Array tempo;
        for (const TempoChange& c : t.tempo) tempo.emplace_back(Object{{"bar", Value(static_cast<std::int64_t>(c.bar))}, {"bpm", Value(c.bpm)}, {"beats", Value(static_cast<std::int64_t>(c.beats))}});
        o.emplace_back("tempo", std::move(tempo));
    }
    if (t.offset != 0) o.emplace_back("offset", t.offset);
    if (!t.markers.empty()) {
        Array markers;
        for (const MusicMarker& m : t.markers) {
            Object x{{"name", Value(m.name)}};
            if (m.bar > 0) { x.emplace_back("bar", static_cast<std::int64_t>(m.bar)); x.emplace_back("beat", m.beat); }
            else x.emplace_back("seconds", m.seconds);
            markers.emplace_back(std::move(x));
        }
        o.emplace_back("markers", std::move(markers));
    }
    return Value(std::move(o));
}

Value music_event_value(const MusicEvent& e) {
    constexpr std::string_view kKinds[] = {"beat", "marker", "track"};
    return Value(Object{{"kind", Value(std::string(kKinds[static_cast<std::size_t>(e.kind)]))}, {"track", Value(static_cast<std::int64_t>(e.track))}, {"bar", Value(static_cast<std::int64_t>(e.bar))},
                        {"beat", Value(static_cast<std::int64_t>(e.beat))}, {"marker", Value(e.marker)}, {"frame", Value(static_cast<std::int64_t>(e.frame))}, {"ahead", Value(e.ahead)}});
}

Value music_value(Engine& e) {
    const Music& m = e.music();
    const MusicState s = m.state();
    const auto name = [&](TrackId id) { const MusicTrackDesc* t = e.track(id); return Value(t != nullptr ? t->id : std::string()); };
    Object o;
    o.emplace_back("track", name(s.track));
    o.emplace_back("bar", static_cast<std::int64_t>(s.bar));
    o.emplace_back("beat", static_cast<std::int64_t>(s.beat));
    o.emplace_back("seconds", s.seconds);
    o.emplace_back("transition", s.transition ? Value(Object{{"to", name(s.next)}, {"in", Value(s.until)}}) : Value());
    Array stems;
    if (const MusicTrackDesc* t = e.track(s.track))
        for (const Stem& stem : t->stems)
            stems.emplace_back(Object{{"id", Value(stem.id)}, {"gain", Value(static_cast<double>(m.stem_gain(stem.id)))}, {"fade", Value(static_cast<double>(m.stem_fade(stem.id)))}, {"playing", Value(m.stem_playing(stem.id))}});
    o.emplace_back("stems", std::move(stems));
    return Value(std::move(o));
}

bool window_from_json(const Value& doc, LoudnessWindow& out, std::string& error) {
    if (doc.type() != core::json::Type::Object) { error = "loudness_window must be an object"; return false; }
    LoudnessWindow w;
    for (const auto& [key, value] : doc.as_object()) {
        if (key == "enabled" && value.type() == core::json::Type::Bool) w.enabled = value.as_bool();
        else if (key == "height_db" && value.is_number() && value.as_double() >= 1 && value.as_double() <= 160) w.height_db = f(value.as_double());
        else if ((key == "rise" || key == "fall") && value.is_number() && value.as_double() >= 0 && value.as_double() <= 60)
            (key == "rise" ? w.rise : w.fall) = f(value.as_double());
        else {
            error = "invalid loudness_window." + key + " (enabled is a boolean, height_db 1 to 160, rise and fall 0 to 60 seconds)";
            return false;
        }
    }
    out = w;
    return true;
}

Value window_to_json(const LoudnessWindow& w) {
    return Value(Object{{"enabled", Value(w.enabled)}, {"height_db", Value(static_cast<double>(w.height_db))},
                        {"rise", Value(static_cast<double>(w.rise))}, {"fall", Value(static_cast<double>(w.fall))}});
}

bool Engine::load_mixer(const Value& doc, std::string& error) {
    if (doc.type() != core::json::Type::Object) { error = "mixer: not an object"; return false; }
    if (core::newer_format(doc, "jage-audio-mixer", error)) { error = "mixer: " + error; return false; }
    const Value* window = doc.find("loudness_window");
    LoudnessWindow settings;
    if (window && !window_from_json(*window, settings, error)) return false;
    const Value* buses = doc.find("buses");
    // version 2: every bus's effects and every snapshot's effect parameters are checked before anything is defined
    std::vector<std::vector<EffectDesc>> bus_effects;
    if (buses != nullptr && buses->type() == core::json::Type::Array)
        for (const Value& b : buses->as_array()) {
            if (const Value* bypass = b.find("bypass_window"); bypass && bypass->type() != core::json::Type::Bool) {
                error = "mixer: bus " + text(b, "id") + ": bypass_window must be a boolean";
                return false;
            }
            std::vector<EffectDesc> effects;
            if (const Value* fx = b.find("effects"); fx != nullptr && !effects_from_json(*fx, effects, error)) { error = "mixer: bus " + text(b, "id") + ": " + error; return false; }
            bus_effects.push_back(std::move(effects));
        }
    std::vector<CurvePoint> diffraction;
    std::string return_bus;
    if (const Value* env = doc.find("environment"); env != nullptr) {
        if (env->type() != core::json::Type::Object) { error = "mixer: environment is an object"; return false; }
        for (const auto& [key, value] : env->as_object()) {
            if (key == "return_bus") {
                if (value.type() != core::json::Type::String) { error = "mixer: environment.return_bus is a bus id"; return false; }
                return_bus = value.as_string();
            } else if (key == "diffraction") {
                if (value.type() != core::json::Type::Array) { error = "mixer: environment.diffraction is a list of [share, loss] points"; return false; }
                for (const Value& pt : value.as_array()) {
                    if (pt.type() != core::json::Type::Array || pt.as_array().size() != 2 || !pt.as_array()[0].is_number() || !pt.as_array()[1].is_number() ||
                        !std::isfinite(pt.as_array()[0].as_double()) || !std::isfinite(pt.as_array()[1].as_double())) {
                        error = "mixer: environment.diffraction is a list of [share, loss] points";
                        return false;
                    }
                    diffraction.push_back(CurvePoint{f(pt.as_array()[0].as_double()), f(std::clamp(pt.as_array()[1].as_double(), 0.0, 1.0))});
                }
            } else {
                error = "mixer: environment has no member " + key;
                return false;
            }
        }
    }
    if (buses != nullptr && buses->type() == core::json::Type::Array) {
        // parents first: two passes so a bus may name a parent defined after it
        for (int pass = 0; pass < 2; ++pass)
            for (std::size_t bi = 0; bi < buses->as_array().size(); ++bi) {
                const Value& b = buses->as_array()[bi];
                BusDesc d;
                d.effects = bi < bus_effects.size() ? bus_effects[bi] : std::vector<EffectDesc>{};
                d.id = text(b, "id");
                if (d.id.empty()) { error = "mixer: a bus without an id"; return false; }
                d.parent = text(b, "parent");
                d.bypass_window = flag(b, "bypass_window", false);
                d.volume = f(std::clamp(num(b, "volume", 1), 0.0, 1.0));
                d.lowpass_hz = f(num(b, "lowpass_hz", 0));
                d.highpass_hz = f(num(b, "highpass_hz", 0));
                if (const Value* ducks = b.find("ducks"); ducks != nullptr && ducks->type() == core::json::Type::Array)
                    for (const Value& r : ducks->as_array())
                        d.ducks.push_back(DuckRule{text(r, "target"), f(num(r, "duck_to", 0.3)), f(num(r, "attack", 0.08)), f(num(r, "hold", 0.2)), f(num(r, "release", 0.6))});
                (void)define_bus(d);
            }
    }
    if (const Value* snaps = doc.find("snapshots"); snaps != nullptr && snaps->type() == core::json::Type::Array) {
        for (const Value& s : snaps->as_array()) {
            Snapshot snap;
            snap.name = text(s, "name");
            if (const Value* bs = s.find("buses"); bs != nullptr && bs->type() == core::json::Type::Array)
                for (const Value& b : bs->as_array()) {
                    SnapshotBus sb{text(b, "bus"), f(num(b, "volume_db", 0)), f(num(b, "lowpass_hz", 0)), f(num(b, "highpass_hz", 0)), {}};
                    if (const Value* fx = b.find("effects"); fx != nullptr) {
                        if (fx->type() != core::json::Type::Object) { error = "mixer: snapshot " + snap.name + ": a bus's effects map effect ids to their parameters"; return false; }
                        for (const auto& [effect, params] : fx->as_object()) {
                            if (params.type() != core::json::Type::Object) { error = "mixer: snapshot " + snap.name + ": effect " + effect + " maps parameter names to values"; return false; }
                            for (const auto& [param, value] : params.as_object()) {
                                if (!value.is_number() || !std::isfinite(value.as_double())) { error = "mixer: snapshot " + snap.name + ": effect " + effect + " parameter " + param + " is no finite number"; return false; }
                                sb.effects.push_back(SnapshotEffect{effect, param, f(value.as_double())});
                            }
                        }
                    }
                    snap.buses.push_back(std::move(sb));
                }
            if (const Value* w = s.find("weight_curve"); w != nullptr && w->type() != core::json::Type::Null) {
                std::string e;
                if (!curve_from_json(*w, snap.weight, e)) { error = "mixer: snapshot " + snap.name + ": weight_curve: " + e; return false; }
            }
            define_snapshot(snap);
        }
    }
    if (window) (void)set_loudness_window(settings);
    if (!diffraction.empty()) set_diffraction(diffraction);
    if (!return_bus.empty()) set_return_bus(return_bus);
    const std::string start = text(doc, "start_snapshot");
    if (!start.empty()) (void)transition_to(start, 0);
    return true;
}

Value Engine::mixer_json() const {
    const Impl& m = *impl_;
    Object o;
    o.emplace_back("format", "jage-audio-mixer");
    o.emplace_back("version", 2);
    if (m.window.settings != LoudnessWindow{}) o.emplace_back("loudness_window", window_to_json(m.window.settings));
    Array buses;
    for (std::size_t i = 0; i < m.buses.size(); ++i) {
        const BusDesc& d = m.buses[i].desc;
        Object b;
        b.emplace_back("id", d.id);
        if (d.bypass_window) b.emplace_back("bypass_window", true);
        b.emplace_back("parent", i == 0 || m.buses[i].parent <= 0 ? std::string(i == 0 ? "" : "master") : m.buses[static_cast<std::size_t>(m.buses[i].parent)].desc.id);
        b.emplace_back("volume", static_cast<double>(d.volume));
        b.emplace_back("lowpass_hz", static_cast<double>(d.lowpass_hz));
        b.emplace_back("highpass_hz", static_cast<double>(d.highpass_hz));
        Array ducks;
        for (const DuckRule& r : d.ducks) {
            Object x;
            x.emplace_back("target", r.target);
            x.emplace_back("duck_to", static_cast<double>(r.duck_to));
            x.emplace_back("attack", static_cast<double>(r.attack));
            x.emplace_back("hold", static_cast<double>(r.hold));
            x.emplace_back("release", static_cast<double>(r.release));
            ducks.emplace_back(std::move(x));
        }
        b.emplace_back("ducks", std::move(ducks));
        if (!d.effects.empty()) b.emplace_back("effects", effects_to_json(d.effects));
        buses.emplace_back(std::move(b));
    }
    o.emplace_back("buses", std::move(buses));
    Array snaps;
    for (const Snapshot& s : m.snapshots) {
        Object x;
        x.emplace_back("name", s.name);
        Array bs;
        for (const SnapshotBus& b : s.buses) {
            Object y;
            y.emplace_back("bus", b.bus);
            y.emplace_back("volume_db", static_cast<double>(b.volume_db));
            y.emplace_back("lowpass_hz", static_cast<double>(b.lowpass_hz));
            y.emplace_back("highpass_hz", static_cast<double>(b.highpass_hz));
            if (!b.effects.empty()) {
                Object fx;
                for (const SnapshotEffect& se : b.effects) {
                    Value* params = nullptr;
                    for (auto& [k, v] : fx) if (k == se.effect) params = &v;
                    if (params == nullptr) { fx.emplace_back(se.effect, Value(Object{})); params = &fx.back().second; }
                    params->set(se.param, Value(static_cast<double>(se.value)));
                }
                y.emplace_back("effects", Value(std::move(fx)));
            }
            bs.emplace_back(std::move(y));
        }
        x.emplace_back("buses", std::move(bs));
        if (s.weight.bound()) x.emplace_back("weight_curve", curve_to_json(s.weight));
        snaps.emplace_back(std::move(x));
    }
    o.emplace_back("snapshots", std::move(snaps));
    {
        Object env;
        env.emplace_back("return_bus", return_bus());
        Array curve;
        for (const CurvePoint& p : m.env.diffraction) { Array pt; pt.emplace_back(static_cast<double>(p.distance)); pt.emplace_back(static_cast<double>(p.gain)); curve.emplace_back(std::move(pt)); }
        env.emplace_back("diffraction", std::move(curve));
        o.emplace_back("environment", std::move(env));
    }
    if (!m.active_snapshot.empty()) o.emplace_back("start_snapshot", m.active_snapshot);
    return Value(std::move(o));
}

namespace {
// The files below assets/ with one of the suffixes, by suffix, each checked below the project; `rel` is the folder below assets/.
template <std::size_t N>
void collect(std::string_view project, const std::string& rel, const std::array<std::string_view, N>& suffixes, std::array<std::vector<std::string>, N>& out) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(platform::join(platform::join(project, "assets"), rel), entries)) return;
    for (const platform::FileInfo& e : entries) {
        const auto kind = std::ranges::find_if(suffixes, [&](std::string_view suffix) { return e.name.size() > suffix.size() && e.name.ends_with(suffix); });
        if (!e.directory && kind == suffixes.end()) continue;
        const std::string below = rel.empty() ? e.name : rel + "/" + e.name;
        std::string path, error;
        if (!project_asset_file(project, below, path, error)) continue;
        if (e.directory) collect(project, below, suffixes, out);
        else out[static_cast<std::size_t>(kind - suffixes.begin())].push_back(path);
    }
}
bool read_json(const std::string& path, Value& out, std::string& error) {
    std::string t;
    if (!platform::read_text(path, t)) { error = "cannot read " + path; return false; }
    core::json::ParseError pe;
    if (!core::json::parse(t, out, pe)) { error = path + ":" + std::to_string(pe.line) + ": " + pe.message; return false; }
    return true;
}
}  // namespace

std::vector<std::string> project_bus_names(std::string_view project) {
    std::vector<std::string> result;
    for (const auto& path : project_audio_documents(project, ".mixer.json")) {
        Value doc;
        std::string error;
        if (!read_json(path, doc, error)) continue;
        const auto* buses = doc.find("buses");
        if (!buses || buses->type() != core::json::Type::Array) continue;
        for (const auto& bus : buses->as_array())
            if (const auto id = text(bus, "id"); !id.empty()) result.push_back(id);
    }
    return result;
}

std::vector<std::string> project_audio_documents(std::string_view project, std::string_view suffix) {
    std::array<std::vector<std::string>, 1> files;
    collect(project, {}, std::array<std::string_view, 1>{suffix}, files);
    return std::move(files[0]);
}

namespace {
// settings.audio of the project this process runs, set by its loader, and any quality tier limit over it
struct LoadedDesc { std::string folder; EngineDesc desc; };
struct TierAudio {
    std::optional<bool> convolution;
    std::optional<std::uint32_t> reverb_slots;
};
std::mutex& loaded_mutex() { static auto* m = new std::mutex(); return *m; }
std::optional<LoadedDesc>& loaded_slot() { static auto* l = new std::optional<LoadedDesc>(); return *l; }
std::optional<TierAudio>& tier_slot() { static auto* t = new std::optional<TierAudio>(); return *t; }
std::optional<EngineDesc> loaded_desc(std::string_view folder = {}) {
    const std::lock_guard lock(loaded_mutex());
    const auto& l = loaded_slot();
    return l && (folder.empty() || l->folder == platform::normalize(folder)) ? std::optional<EngineDesc>(l->desc) : std::nullopt;
}
}  // namespace

void apply_active_audio_limits(const EngineDesc& base) {
    EngineDesc effective = base;
    std::optional<TierAudio> tier;
    {
        const std::lock_guard lock(loaded_mutex());
        if (const auto& l = loaded_slot()) effective = l->desc;
        tier = tier_slot();
    }
    Engine& e = engine();
    e.set_convolution(tier && tier->convolution ? *tier->convolution : effective.convolution);
    e.set_reverb_slots(tier && tier->reverb_slots ? *tier->reverb_slots : kMaxReverbSlots);
}

void apply_quality_tier(const Value& project_settings, std::string_view tier) {
    Engine& e = engine();
    const EngineDesc d = loaded_desc().value_or(e.desc());
    TierAudio active;
    const Value* q = project_settings.type() == core::json::Type::Object ? project_settings.find("quality") : nullptr;
    const Value* tiers = q != nullptr && q->type() == core::json::Type::Object ? q->find("tiers") : nullptr;
    const Value* block = tiers != nullptr && tiers->type() == core::json::Type::Object ? tiers->find(tier) : nullptr;
    if (block != nullptr && block->type() == core::json::Type::Object) {
        if (const Value* c = block->find("audio.convolution")) {
            if (c->type() == core::json::Type::Bool) active.convolution = c->as_bool();
            else core::emit(core::Severity::Warning, "audio", "quality: tier " + std::string(tier) + " key audio.convolution is true or false");
        }
        if (const Value* n = block->find("audio.reverb_slots")) {
            if (n->is_number() && n->as_double() >= 1 && n->as_double() <= kMaxReverbSlots) active.reverb_slots = static_cast<std::uint32_t>(n->as_double());
            else core::emit(core::Severity::Warning, "audio", "quality: tier " + std::string(tier) + " key audio.reverb_slots is 1 to 8");
        }
    }
    {
        const std::lock_guard lock(loaded_mutex());
        if (active.convolution || active.reverb_slots) tier_slot() = active;
        else tier_slot().reset();
    }
    e.set_convolution(active.convolution.value_or(d.convolution));
    e.set_reverb_slots(active.reverb_slots.value_or(kMaxReverbSlots));
}

namespace { std::atomic<bool> g_hold_reads{false}; }
void hold_project_audio_reads(bool on) noexcept { g_hold_reads.store(on, std::memory_order_release); }

ProjectAudio read_project_audio(std::string_view project, const ClipPolicy& policy) {
    JAGE_PROFILE_ZONE("project-audio", "audio");
    while (g_hold_reads.load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
    ProjectAudio read;
    read.project = std::string(project);
    std::array<std::vector<std::string>, 4> files;
    collect(project, {}, std::array<std::string_view, 4>{".mixer.json", ".soundgroup.json", ".music.json", ".effectchain.json"}, files);
    for (const std::string& p : files[3]) {
        Value doc;
        std::string error;
        EffectChainDesc chain;
        if (!read_json(p, doc, error) || !chain_from_json(doc, chain, error)) { read.issues.push_back(p + ": " + error); continue; }
        if (chain.id.empty()) chain.id = p;
        read.chains.push_back(std::move(chain));
    }
    for (const std::string& p : files[0]) {
        Value doc;
        std::string error;
        if (read_json(p, doc, error)) read.mixers.push_back(std::move(doc));
        else read.issues.push_back(error);
    }
    for (const std::string& p : files[1]) {
        Value doc;
        std::string error;
        SoundGroupDesc g;
        if (read_json(p, doc, error) && group_from_json(doc, project, policy, g, error)) read.groups.push_back(std::move(g));
        else read.issues.push_back(error);
    }
    for (const std::string& p : files[2]) {
        Value doc;
        std::string error;
        MusicTrackDesc t;
        if (read_json(p, doc, error) && track_from_json(doc, project, policy, t, error)) read.tracks.push_back(std::move(t));
        else read.issues.push_back(error);
    }
    std::string table, error;
    if (project_asset_file(project, kSurfaceTableDocument.substr(7), table, error) && platform::exists(table)) {
        Value doc;
        SurfaceTable surfaces;
        if (!read_json(table, doc, error)) read.issues.push_back(error);
        else if (!surface_table_from_json(doc, surfaces, error)) read.issues.push_back(table + ": " + error);
        else {
            read_surface_groups(surfaces, project, policy, read.surface_groups);
            read.surfaces = std::move(doc);
        }
    }
    return read;
}

std::size_t define_project_audio(const ProjectAudio& read, std::vector<std::string>& issues) {
    Engine& e = engine();
    e.impl().project = read.project;  // the folder its convolutions load their impulse responses from
    issues.insert(issues.end(), read.issues.begin(), read.issues.end());
    std::size_t loaded = read.chains.size() + read.groups.size() + read.tracks.size();
    for (const EffectChainDesc& c : read.chains) (void)e.define_chain(c);  // first, so a zone names them by their id
    for (const Value& doc : read.mixers) {
        std::string error;
        if (e.load_mixer(doc, error)) ++loaded;
        else issues.push_back(error);
    }
    for (const SoundGroupDesc& g : read.groups) (void)e.define_group(g);
    for (const MusicTrackDesc& t : read.tracks) (void)e.define_track(t);
    if (read.surfaces) {
        std::string error;
        SurfaceTable surfaces;
        if (surface_table_from_json(*read.surfaces, surfaces, error)) {
            define_surface_groups(read.surface_groups);
            set_surface_table(surfaces, 0, read.project);
            ++loaded;
        }
    }
    return loaded;
}

std::size_t load_project_audio(std::string_view project, std::vector<std::string>& issues) {
    return define_project_audio(read_project_audio(project, engine().desc().clips), issues);
}

namespace {
EngineDesc engine_desc_from(const Value* a) {
    EngineDesc d;
    if (a == nullptr || a->type() != core::json::Type::Object) return d;
    if (const std::int64_t rate = static_cast<std::int64_t>(num(*a, "sample_rate", 0)); rate >= 8000) d.rate = static_cast<std::uint32_t>(rate);
    // a period is 256 frames at most, 5.3 ms at 48 kHz, so a sound starts within a frame of its call; a smaller one is taken
    if (const double period = num(*a, "dsp_buffer_size", 0); period >= 32) d.period_frames = static_cast<std::uint32_t>(std::min(period, 256.0));
    if (const double real = num(*a, "real_voices", 0); real >= 1) d.real_voices = static_cast<int>(real);
    if (const double virt = num(*a, "virtual_voices", 0); virt >= 1) d.max_voices = static_cast<int>(std::min(virt, static_cast<double>(kMaxPool)));
    d.binaural = flag(*a, "binaural", false);
    d.object_audio = flag(*a, "object_audio", false);
    (void)layout_from_name(text(*a, "speaker_layout"), d.channels);
    if (const double slots = num(*a, "reverb_slots", 0); slots >= 1) d.reverb_slots = static_cast<std::uint32_t>(std::min(slots, static_cast<double>(kMaxReverbSlots)));
    if (const double events = num(*a, "surface_events_per_frame", -1); events >= 0) d.surface_events_per_frame = static_cast<std::uint32_t>(std::min(events, 256.0));
    if (const double pairs = num(*a, "sliding_pairs", -1); pairs >= 0) d.sliding_pairs = static_cast<std::uint32_t>(std::min(pairs, 64.0));
    if (const double depth = num(*a, "portal_depth", 0); depth >= 1) d.portal_depth = static_cast<std::uint32_t>(std::min(depth, static_cast<double>(kMaxPortalDepth)));
    if (const double paths = num(*a, "path_updates_per_frame", 0); paths >= 1) d.path_updates_per_frame = static_cast<std::uint32_t>(std::min(paths, 1024.0));
    if (const double moved = num(*a, "move_threshold", -1); moved >= 0 && moved <= 100) d.move_threshold = static_cast<float>(moved);
    if (const Value* conv = a->find("convolution"); conv != nullptr && conv->type() == core::json::Type::Bool) d.convolution = conv->as_bool();
    if (const double records = num(*a, "contact_log", -1); records >= 0) d.contact_log = static_cast<std::uint32_t>(std::min(records, 1048576.0));
    return d;
}

// the engine's own choices stay: its device, its capture and what a caller set besides the project
EngineDesc over(EngineDesc base, const EngineDesc& project) {
    EngineDesc d = project;
    d.device = std::move(base.device);
    d.capture = std::move(base.capture);
    d.object_renderer = std::move(base.object_renderer);
    d.occlusion_interval = base.occlusion_interval;
    d.occlusion_smooth = base.occlusion_smooth;
    d.ray_budget = base.ray_budget;
    d.schedule_lead = base.schedule_lead;
    d.clips = base.clips;
    return d;
}

Value effective_audio(const EngineDesc& d) {
    const auto whole = [](auto v) { return Value(static_cast<std::int64_t>(v)); };
    return Value(Object{{"audio.sample_rate", whole(d.rate)}, {"audio.dsp_buffer_size", whole(d.period_frames)}, {"audio.real_voices", whole(d.real_voices)},
                        {"audio.virtual_voices", whole(d.max_voices)}, {"audio.binaural", Value(d.binaural)}, {"audio.reverb_slots", whole(d.reverb_slots)},
                        {"audio.surface_events_per_frame", whole(d.surface_events_per_frame)}, {"audio.sliding_pairs", whole(d.sliding_pairs)},
                        {"audio.contact_log", whole(d.contact_log)}, {"audio.portal_depth", whole(d.portal_depth)},
                        {"audio.path_updates_per_frame", whole(d.path_updates_per_frame)}, {"audio.move_threshold", Value(static_cast<double>(d.move_threshold))},
                        {"audio.convolution", Value(d.convolution)}, {"audio.speaker_layout", Value(std::string(d.channels == 0 ? "auto" : layout_name(d.channels)))},
                        {"audio.object_audio", Value(d.object_audio)}});
}

void load_audio(const scene::ProjectLoad& p, std::vector<std::string>& issues) {
    static auto* before = new EngineDesc();  // what the last loaded project named, also after its unload
    EngineDesc next;
    bool changed = false, unloaded = false, had_tier = false, switched = false;
    {
        const std::lock_guard lock(loaded_mutex());
        if (p.project == nullptr) {
            had_tier = tier_slot().has_value();
            loaded_slot().reset();
            tier_slot().reset();
            unloaded = true;
        } else {
            const Value* settings = p.find("audio");
            next = engine_desc_from(settings);
            if (const Value* layout = settings != nullptr ? settings->find("speaker_layout") : nullptr; layout != nullptr)
                if (std::uint32_t channels = 0; layout->type() != core::json::Type::String || !layout_from_name(layout->as_string(), channels))
                    issues.push_back("audio.speaker_layout is auto, mono, stereo, quad, 5.1 or 7.1: the endpoint's own layout is used");
            const std::string folder = platform::normalize(p.project->folder());
            if (loaded_slot() && loaded_slot()->folder != folder) {
                switched = true;
                tier_slot().reset();
            }
            loaded_slot() = LoadedDesc{folder, next};
            changed = core::json::write(effective_audio(next)) != core::json::write(effective_audio(*before));
            *before = next;
        }
    }
    Engine& e = engine();
    if (unloaded) {
        if (had_tier) {
            e.set_convolution(e.desc().convolution);
            e.set_reverb_slots(kMaxReverbSlots);
        }
        return;
    }
    // an engine the editor started on other settings starts again on these; a player starts its own
    if (!changed || p.host != scene::ProjectHost::Editor || !e.running()) {
        if (switched) {
            e.set_convolution(next.convolution);
            e.set_reverb_slots(kMaxReverbSlots);
        }
        return;
    }
    std::string error;
    next = over(e.desc(), next);
    e.stop();
    if (!e.start(next, error)) core::emit(core::Severity::Error, "audio", "the audio engine did not start on the project's settings: " + error);
    else apply_active_audio_limits(next);
}
// the running engine's where one runs, so a host that forgot to hand the settings over shows
Value effective_loaded_audio() { return effective_audio(engine().running() ? engine().desc() : loaded_desc().value_or(EngineDesc{})); }
constexpr std::string_view kAudioSection[] = {"audio"};
JAGE_PROJECT_LOADER("audio", kAudioSection, scene::kClientHosts, "a server has no audio engine", &load_audio, &effective_loaded_audio);
}  // namespace

EngineDesc project_engine_desc(std::string_view project) {
    std::string t;
    Value doc;
    core::json::ParseError pe;
    if (project.empty() || !platform::read_text(platform::join(project, "project.json"), t) || !core::json::parse(t, doc, pe)) return {};
    const Value* settings = doc.find("settings");
    return engine_desc_from(settings != nullptr ? settings->find("audio") : nullptr);
}

EngineDesc run_engine_desc(std::string_view project) {
    if (std::optional<EngineDesc> d = loaded_desc(project)) return *d;
    return project_engine_desc(project);
}

std::optional<ClipPolicy> loaded_clip_policy(std::string_view project) {
    if (const auto d = loaded_desc(project)) return d->clips;
    return std::nullopt;
}

namespace {
std::atomic<bool> g_without_audio{false};
std::atomic<std::uint32_t> g_audio_run{0};
std::atomic<bool> g_open_failed{false};  // the run has no audio because its device did not open
}  // namespace

namespace {
std::mutex& reason_mutex() { static auto* m = new std::mutex(); return *m; }
std::string& without_reason() { static auto* r = new std::string(); return *r; }
}  // namespace

void set_run_without_audio(bool without, std::string_view reason) {
    {
        const std::lock_guard lock(reason_mutex());
        without_reason() = without ? std::string(reason) : std::string();
    }
    g_open_failed.store(false);
    g_without_audio.store(without);
    g_audio_run.fetch_add(1);
}
void output_did_not_open(const std::string& why) {
    set_run_without_audio(true, "the audio device did not open: " + why);
    g_open_failed.store(true);
}
bool run_without_audio() { return g_without_audio.load(); }
std::uint32_t audio_run_serial() { return g_audio_run.load(); }

namespace {
// What a host that brings no device starts, or false with the reason; true with nothing to start while the engine runs or opens.
bool output_to_start(std::optional<EngineDesc>& start, std::string& error) {
    Engine& e = engine();
    e.take_opened();
    if (e.running() || e.opening()) return true;
    if (run_without_audio()) {
        const std::lock_guard lock(reason_mutex());
        error = without_reason().empty() ? "this run has no audio (--audio-device none or a server)" : without_reason();
        return false;
    }
    start = e.desc();
    if (const std::optional<EngineDesc> loaded = loaded_desc()) start = over(std::move(*start), *loaded);
    std::string device;
    if (platform::get_env("JAGE_AUDIO_DEVICE", device)) start->device = device;
    else if (platform::get_env("CI", device) || !platform::has_display()) start->device = "null";
    return true;
}
}  // namespace

bool ensure_started(std::string& error) {
    std::optional<EngineDesc> d;
    if (!output_to_start(d, error)) return false;
    if (!d) return true;
    if (!engine().start(*d, error)) return false;
    apply_active_audio_limits(*d);
    return true;
}

bool ensure_started_beside(std::string& error) {
    if (g_open_failed.load()) set_run_without_audio(false);
    std::optional<EngineDesc> d;
    if (!output_to_start(d, error)) return false;
    if (d) {
        engine().start_beside(*d);
        apply_active_audio_limits(*d);
    }
    return true;
}

}  // namespace jage::audio
