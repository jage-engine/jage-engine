// The audio functions of the script ABI (manual chapter 22, "Engine services"; chapter 30, "C# surface").
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "director.hpp"
#include "jage/assets/load_recording.hpp"
#include "jage/audio/voice.hpp"
#include "jage/replication/session.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/physics/physics.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/text_output.hpp"

namespace jage::audio {
namespace {
using core::json::Value;

std::recursive_mutex& mutex() { return director_mutex(); }

std::string_view view(const char* t, std::uint32_t n) { return t != nullptr ? std::string_view(t, n) : std::string_view(); }

// a float clip made by SetData from a compressed one is said above this: 16 MiB, 43 s of stereo at 48 kHz
constexpr std::uint64_t kSetDataWarnBytes = std::uint64_t{16} << 20;

// once per key and process, under the director's lock
void warn_once(const std::string& key, const std::string& message) {
    static auto* said = new std::set<std::string, std::less<>>();
    if (said->insert(key).second) core::emit(core::Severity::Warning, "audio", message);
}

bool parse(std::string_view text, Value& out) {
    core::json::ParseError e;
    if (!core::json::parse(text, out, e)) {
        core::emit(core::Severity::Error, "audio", "document: " + e.message);
        return false;
    }
    return true;
}

Engine& started() {
    std::string error;
    static std::atomic<std::uint32_t> reported{~0u};
    if (!ensure_started(error) && reported.exchange(audio_run_serial()) != audio_run_serial()) {
        core::emit(run_without_audio() ? core::Severity::Info : core::Severity::Error, "audio", "the audio engine did not start: " + error);
    }
    return engine();
}

std::uint32_t available() {
    const std::lock_guard lock(mutex());
    (void)started();
    return 1;
}

std::uint64_t clip_load(std::uint64_t asset) {
    const std::lock_guard lock(mutex());
    std::string error;
    // a clip is data: loading one starts no device
    const std::string project = project_folder();
    if (core::on_frame_thread() && !scripting::fixed_clock())
        return add_clip_handle(load_script_asset_async(project, asset));
    const EngineDesc desc = engine().running() ? engine().desc() : run_engine_desc(project);
    ClipRef c = find_prewarmed_clip(project, asset, desc.clips);
    if (c == nullptr) c = load_clip_asset(project, asset, desc.clips, error);
    if (c == nullptr) { core::emit(core::Severity::Warning, "audio", "clip " + assets::AssetId{asset}.str() + ": " + error); return 0; }
    const_cast<Clip&>(*c).info.asset = asset;
    return add_clip_handle(std::move(c));
}

std::uint64_t clip_load_memory(std::uint64_t asset) {
    const std::lock_guard lock(mutex());
    const std::string project = project_folder();
    if (core::on_frame_thread() && !scripting::fixed_clock())
        return add_clip_handle(load_script_asset_async(project, asset, true));
    ClipPolicy policy = engine().running() ? engine().desc().clips : run_engine_desc(project).clips;
    policy.keep_in_memory = true;
    ClipRef clip = load_clip_asset_async(project, asset, policy);
    return clip != nullptr ? add_clip_handle(std::move(clip)) : 0;
}

void write_abi_error(std::string_view message, char** error_out, std::uint32_t* error_length) {
    if (error_out != nullptr) *error_out = nullptr;
    if (error_length != nullptr) *error_length = 0;
    if (error_out == nullptr || error_length == nullptr || message.empty()) return;
    if (void* buf = scripting::api().memory_alloc(message.size(), 1)) {
        std::memcpy(buf, message.data(), message.size());
        *error_out = static_cast<char*>(buf);
        *error_length = static_cast<std::uint32_t>(message.size());
    }
}

char ascii_lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

bool strip_root_prefix(std::string_view path, std::string_view root, bool ignore_case, std::string_view& tail) noexcept {
    while (root.size() > 1 && root.back() == '/' && !(root.size() == 3 && root[1] == ':' && root[2] == '/') && platform::volume_prefix_length(root) != root.size()) root.remove_suffix(1);
    if (root.empty() || path.size() < root.size()) return false;
    for (std::size_t i = 0; i < root.size(); ++i) {
        const char a = ignore_case ? ascii_lower(path[i]) : path[i];
        const char b = ignore_case ? ascii_lower(root[i]) : root[i];
        if (a != b) return false;
    }
    if (path.size() == root.size()) {
        tail = {};
        return true;
    }
    if (root.back() == '/') tail = path.substr(root.size());
    else if (path[root.size()] == '/') tail = path.substr(root.size() + 1);
    else return false;
    while (!tail.empty() && tail.front() == '/') tail.remove_prefix(1);
    return true;
}

bool valid_file_request(std::string_view raw, std::string& error) {
    if (raw.empty()) { error = "audio clip path is empty"; return false; }
    for (const char ch : raw) {
        const auto b = static_cast<unsigned char>(ch);
        if (b < 0x20u || b == 0x7Fu) { error = "audio clip path holds an invalid control character"; return false; }
    }
    return true;
}

bool contain_audio_file_path(std::string input, std::shared_ptr<const platform::ResolvedRoot> project, const std::string& bound,
                             std::string& full, std::string& error) {
    std::replace(input.begin(), input.end(), '\\', '/');
    const platform::PathForm form = platform::host_path_form();
    if (!platform::is_absolute(input)) {
        platform::ResolvedRoot persistent(platform::persistent_data_path());
        return persistent.inside(input, full, error);
    }

    std::vector<std::shared_ptr<const platform::ResolvedRoot>> roots;
    std::set<std::string, std::less<>> seen;
    auto add_folder = [&](std::string folder) {
        if (folder.empty()) return;
        const std::string key = platform::normalize(folder);
        if (key.empty() || !seen.insert(key).second) return;
        roots.push_back(std::make_shared<platform::ResolvedRoot>(std::move(folder)));
    };
    add_folder(platform::persistent_data_path());
    add_folder(platform::temporary_cache_path());
    add_folder(platform::shared_data_path());
    add_folder(platform::configured_loose_data_path());
    if (project != nullptr) {
        const std::string key = platform::normalize(project->as_given());
        if (!key.empty() && seen.insert(key).second) roots.push_back(std::move(project));
    } else {
        add_folder(bound);
    }
    add_folder(platform::package_roots().layout);

    const bool ignore_case = form == platform::PathForm::Windows;
    std::string last_error;
    for (const auto& root : roots) {
        std::string_view tail;
        const std::string given = platform::normalize(root->as_given());
        bool matched = strip_root_prefix(input, given, ignore_case, tail);
        if (!matched) {
            const std::string resolved = root->resolved();
            if (!resolved.empty()) matched = strip_root_prefix(input, resolved, ignore_case, tail);
        }
        if (!matched) continue;
        std::string candidate_err;
        if (root->inside(tail, full, candidate_err)) return true;
        if (!candidate_err.empty()) last_error = std::move(candidate_err);
    }
    error = !last_error.empty() ? last_error : "audio clip path is outside the allowed folders";
    return false;
}

std::uint64_t clip_load_file(const char* path, std::uint32_t length, char** error_out, std::uint32_t* error_length) {
    if (error_out != nullptr) *error_out = nullptr;
    if (error_length != nullptr) *error_length = 0;
    const std::lock_guard lock(mutex());
    const std::string_view raw = view(path, length);
    std::string error;
    if (!valid_file_request(raw, error)) {
        write_abi_error(error, error_out, error_length);
        return 0;
    }
    const std::optional<ClipPolicy> policy = engine().running() ? std::optional(engine().desc().clips) : std::nullopt;
    const std::string bound = bound_project_folder();
    auto read = [file = std::string(raw), root = project_root(), bound, policy](std::string& reason) -> ClipRef {
        std::string full;
        if (!contain_audio_file_path(file, root, bound, full, reason)) return nullptr;
        ClipRef clip = load_runtime_clip_file(full, policy ? *policy : (bound.empty() ? ClipPolicy{} : run_engine_desc(bound).clips), reason);
        if (clip && assets::recording_loads()) {
            const bool ignore_case = platform::host_path_form() == platform::PathForm::Windows;
            std::string_view relative;
            const auto under_assets = [&](std::string_view folder) {
                return !folder.empty() && strip_root_prefix(full, platform::join(folder, "assets"), ignore_case, relative);
            };
            if (under_assets(bound) || (root && (under_assets(root->as_given()) || under_assets(root->resolved()))))
                assets::record_load(relative);
        }
        return clip;
    };
    if (core::on_frame_thread() && !scripting::fixed_clock())
        return add_clip_handle(queue_clip_read(bound, raw, std::move(read)));
    ClipRef c = read(error);
    if (c == nullptr) {
        write_abi_error(error, error_out, error_length);
        return 0;
    }
    return add_clip_handle(std::move(c));
}

std::uint64_t clip_create(const char* name, std::uint32_t length, std::uint32_t frames, std::uint32_t channels, std::uint32_t rate, std::int32_t stream) {
    const std::lock_guard lock(mutex());
    assets::AudioClip pcm;
    pcm.sample_rate = rate;
    pcm.channels = static_cast<std::uint16_t>(assets::audio_bed(channels) ? channels : std::clamp<std::uint32_t>(channels, 1, 2));
    pcm.samples.assign(static_cast<std::size_t>(frames) * pcm.channels, 0.0f);
    // samples made in code play from memory as they are, a streamed one too: ready at once, nothing to derive
    (void)stream;
    std::string error;
    ClipRef c = make_clip(pcm, ClipFormat::Float32, std::string(view(name, length)), error);
    if (c == nullptr) { core::emit(core::Severity::Error, "audio", "AudioClip.Create: the clip was not made: " + error); return 0; }
    return add_clip_handle(std::move(c));
}

std::int32_t clip_data(std::uint64_t handle, std::int32_t write, float* data, std::uint32_t offset, std::uint32_t frames) {
    const std::lock_guard lock(mutex());
    ClipRef c = clip_handle(handle);
    if (c == nullptr || data == nullptr) return 0;
    std::string error;
    // a clip still deriving answers false at once, said once: the caller waits for Ready()
    const ClipState state = clip_state(*c);
    if (state != ClipState::Ready) {
        warn_once(c->info.name + " deriving", "AudioClip." + std::string(write != 0 ? "SetData" : "GetData") + " on clip " + c->info.name + ": " +
                  (state == ClipState::Pending ? "the clip is still deriving, so the call answers false until AudioClip.IsReady (await AudioClip.Ready)" : "the clip did not derive"));
        return 0;
    }
    c = settled_clip(c);
    if (c == nullptr) return 0;
    // a streamed clip stays read-only, as the mixer streams it: its samples come out, none go in
    if (write != 0 && c->info.streamed()) {
        warn_once(c->info.name + " streamed", "AudioClip.SetData on clip " + c->info.name + ": a streamed clip (over the streaming threshold) is read-only; make one with AudioClip.Create to write samples");
        return 0;
    }
    if (write == 0) return clip_read_samples(*c, offset, frames, data, error) ? 1 : 0;
    assets::AudioClip pcm;
    if (!clip_samples(*c, pcm, error)) return 0;
    const std::size_t ch = pcm.channels;
    for (std::uint32_t f = 0; f < frames; ++f)
        for (std::size_t k = 0; k < ch; ++k) {
            const std::size_t i = (static_cast<std::size_t>(offset) + f) * ch + k;
            if (i < pcm.samples.size()) pcm.samples[i] = data[f * ch + k];
        }
    // voices playing the old data keep it; the handle names the new clip
    ClipRef updated = make_clip(pcm, ClipFormat::Float32, c->info.name, error);
    if (updated == nullptr) { core::emit(core::Severity::Error, "audio", "AudioClip.SetData: " + error); return 0; }
    if (c->info.format != ClipFormat::Float32 && updated->info.bytes > kSetDataWarnBytes)
        warn_once(c->info.name + " float", "AudioClip.SetData made clip " + c->info.name + " a float clip in memory: " + std::to_string(updated->info.bytes >> 20) + " MiB, " +
                  std::to_string(updated->info.bytes / std::max<std::uint64_t>(1, c->info.bytes)) + " times its compressed size");
    const_cast<Clip&>(*updated).info.asset = c->info.asset;
    const_cast<Clip&>(*updated).info.runtime_id = c->info.runtime_id;
    replace_clip_handle(handle, std::move(updated));
    return 1;
}

double clip_info_of(std::uint64_t handle, std::uint32_t what) {
    const std::lock_guard lock(mutex());
    ClipRef c = clip_handle(handle);
    if (c == nullptr) return 0;
    const ClipInfo facts = clip_facts(*c);
    switch (what) {
        case JAGE_AUDIO_CLIP_FRAMES: return static_cast<double>(facts.frames);
        case JAGE_AUDIO_CLIP_CHANNELS: return facts.channels;
        case JAGE_AUDIO_CLIP_RATE: return facts.rate;
        case JAGE_AUDIO_CLIP_SECONDS: return facts.seconds();
        case JAGE_AUDIO_CLIP_ASSET: return static_cast<double>(c->info.id());
        case JAGE_AUDIO_CLIP_RESIDENT: return c->pending == nullptr && !facts.streamed() ? 1 : 0;
        case JAGE_AUDIO_CLIP_STATE: return static_cast<double>(clip_state(*c));
        default: return 0;
    }
}

std::uint64_t clip_asset(std::uint64_t handle) {
    const std::lock_guard lock(mutex());
    ClipRef c = clip_handle(handle);
    return c == nullptr ? 0 : c->info.id();
}

void clip_release(std::uint64_t handle) {
    const std::lock_guard lock(mutex());
    release_clip_handle(handle);
}

std::uint32_t bus(const char* id, std::uint32_t length, const char* parent, std::uint32_t parent_length, float volume) {
    const std::lock_guard lock(mutex());
    BusDesc d;
    d.id = std::string(view(id, length));
    d.parent = std::string(view(parent, parent_length));
    d.volume = std::clamp(volume, 0.0f, 1.0f);
    Engine& e = started();
    if (const BusId b = e.find_bus(d.id); b != 0xFFFFFFFFu) d.effects = e.impl().buses[b].desc.effects;  // the mixer document's, AudioEffects.Define changes them
    return e.define_bus(d);
}

std::int32_t bus_duck(std::uint32_t b, const char* target, std::uint32_t length, const float* env) {
    const std::lock_guard lock(mutex());
    Engine& e = started();
    if (b >= e.impl().buses.size() || env == nullptr) return 0;
    BusDesc d = e.impl().buses[b].desc;
    d.parent = e.impl().buses[b].parent > 0 ? e.impl().buses[static_cast<std::size_t>(e.impl().buses[b].parent)].desc.id : std::string();
    d.ducks.push_back(DuckRule{std::string(view(target, length)), env[0], env[1], env[2], env[3]});
    (void)e.define_bus(d);
    return 1;
}

std::int32_t bus_set(std::uint32_t b, std::uint32_t what, float value) {
    const std::lock_guard lock(mutex());
    Engine& e = started();
    if (b >= e.impl().buses.size()) return 0;
    if (what == JAGE_AUDIO_BUS_VOLUME) e.set_bus_volume(b, value);
    else if (what == JAGE_AUDIO_BUS_MUTE) e.set_bus_mute(b, value != 0);
    else if (what == JAGE_AUDIO_BUS_SOLO) e.set_bus_solo(b, value != 0);
    else if (what == JAGE_AUDIO_BUS_BYPASS_WINDOW) e.impl().buses[b].desc.bypass_window = value != 0;
    else return 0;
    return 1;
}

std::int32_t bus_get(std::uint32_t b, std::uint32_t what, float* out) {
    if (out == nullptr) return 0;
    const std::lock_guard lock(mutex());
    Engine& e = started();
    if (b >= e.impl().buses.size()) return 0;
    const auto& rec = e.impl().buses[b];
    if (what == JAGE_AUDIO_BUS_VOLUME) { *out = rec.desc.volume; return 1; }
    if (what == JAGE_AUDIO_BUS_MUTE) { *out = rec.mute ? 1.0f : 0.0f; return 1; }
    if (what == JAGE_AUDIO_BUS_SOLO) { *out = rec.solo ? 1.0f : 0.0f; return 1; }
    if (what == JAGE_AUDIO_BUS_BYPASS_WINDOW) { *out = rec.desc.bypass_window ? 1.0f : 0.0f; return 1; }
    return 0;
}

std::uint32_t bus_find(const char* id, std::uint32_t length) {
    const std::lock_guard lock(mutex());
    return engine().find_bus(view(id, length));
}

float user_volume(const char* id, std::uint32_t length, float value) {
    const std::lock_guard lock(mutex());
    Engine& e = engine();
    if (value >= 0) e.set_user_volume(view(id, length), value);
    return e.user_volume(view(id, length));
}

std::int32_t mixer(const char* json, std::uint32_t length) {
    const std::lock_guard lock(mutex());
    Value doc;
    std::string error;
    if (!parse(view(json, length), doc)) return 0;
    if (!started().load_mixer(doc, error)) { core::emit(core::Severity::Error, "audio", error); return 0; }
    return 1;
}

std::int32_t snapshot(const char* names, std::uint32_t length, const float* weights, std::uint32_t count, float seconds) {
    const std::lock_guard lock(mutex());
    if (length == 0 && count == 1) return started().transition_to({}, seconds) ? 1 : 0;
    std::vector<std::string> list;
    std::string_view rest = view(names, length);
    while (!rest.empty()) {
        const std::size_t nl = rest.find('\n');
        list.emplace_back(rest.substr(0, nl));
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
    }
    std::vector<float> w(list.size(), 1.0f);
    for (std::size_t i = 0; i < w.size() && weights != nullptr && i < count; ++i) w[i] = weights[i];
    return started().transition_weighted(list, w, seconds) ? 1 : 0;
}

std::uint32_t group(const char* json, std::uint32_t length) {
    const std::lock_guard lock(mutex());
    Value doc;
    if (!parse(view(json, length), doc)) return 0;
    SoundGroupDesc g;
    std::string error;
    Engine& e = started();
    if (!group_from_json(doc, project_folder(), e.desc().clips, g, error)) { core::emit(core::Severity::Error, "audio", error); return 0; }
    return e.define_group(g);
}

std::uint32_t group_find(const char* id, std::uint32_t length) {
    const std::lock_guard lock(mutex());
    return engine().find_group(view(id, length));
}

std::uint64_t play(std::uint32_t g, const float* position, float volume, float pitch) {
    const std::lock_guard lock(mutex());
    PlayOptions o;
    if (position != nullptr) o.position = {position[0], position[1], position[2]};
    o.volume_scale = volume;
    o.pitch_scale = pitch;
    return started().play(g, o).packed();
}

std::uint64_t play_clip(std::uint64_t clip, const char* params, std::uint32_t length, const float* position, float volume, float pitch, double delay) {
    const std::lock_guard lock(mutex());
    PlaybackParams p;
    if (length > 0) {
        Value doc;
        std::string error;
        if (!parse(view(params, length), doc) || !params_from_json(doc, p, error)) return 0;
    }
    PlayOptions o;
    if (position != nullptr) o.position = {position[0], position[1], position[2]};
    o.volume_scale = volume;
    o.pitch_scale = pitch;
    o.delay = delay;
    return started().play(clip_handle(clip), p, o).packed();
}

struct ScriptGenerator {
    ScriptGenerator(JageAudioFillFn callback, std::uint64_t id) : fill{callback}, token{id} {}
    ScriptGenerator(const ScriptGenerator&) = delete;
    ScriptGenerator& operator=(const ScriptGenerator&) = delete;
    JageAudioFillFn fill;
    std::uint64_t token;
    ~ScriptGenerator() { jage::scripting::managed_call(fill, token, nullptr, 0u, 0u, 0u); }
};

std::uint64_t play_stream(const char* name, std::uint32_t length, std::uint32_t channels, JageAudioFillFn fill, std::uint64_t token) {
    if (!fill || (length != 0 && !name)) return 0;
    const std::lock_guard lock(mutex());
    auto owner = std::make_shared<ScriptGenerator>(fill, token);
    return started().play_stream([owner](std::span<float> pcm, std::uint64_t first, std::uint32_t rate) {
        jage::scripting::managed_call(owner->fill, owner->token, pcm.data(), static_cast<std::uint32_t>(pcm.size()), first, rate);
    }, channels, view(name, length)).packed();
}

std::uint64_t stream_underruns(std::uint64_t voice) {
    const std::lock_guard lock(mutex());
    return engine().stream_underruns(VoiceHandle::unpack(voice));
}

double voice_get(std::uint64_t voice, std::uint32_t what) {
    const std::lock_guard lock(mutex());
    const VoiceState s = engine().voice(VoiceHandle::unpack(voice));
    switch (what) {
        case JAGE_AUDIO_VOICE_ACTIVE: return s.active ? 1 : 0;
        case JAGE_AUDIO_VOICE_VIRTUAL: return s.virtualized ? 1 : 0;
        case JAGE_AUDIO_VOICE_GAIN: return static_cast<double>(s.current_gain);
        case JAGE_AUDIO_VOICE_VOLUME_SCALE: return static_cast<double>(s.volume_scale);
        case JAGE_AUDIO_VOICE_PITCH_SCALE: return static_cast<double>(s.pitch_scale);
        case JAGE_AUDIO_VOICE_PITCH: return static_cast<double>(s.pitch);
        case JAGE_AUDIO_VOICE_TIME: return s.time;
        case JAGE_AUDIO_VOICE_REAL: return s.real ? 1 : 0;
        case JAGE_AUDIO_VOICE_CLARITY: return static_cast<double>(s.occlusion_clarity);
        case JAGE_AUDIO_VOICE_LOWPASS: return static_cast<double>(s.lowpass_hz);
        case JAGE_AUDIO_VOICE_STARTED: return s.started_at;
        case JAGE_AUDIO_VOICE_GROUP: return s.group;
        default: return 0;
    }
}

std::int32_t voice_set(std::uint64_t voice, std::uint32_t what, const float* value) {
    const std::lock_guard lock(mutex());
    Engine& e = engine();
    const VoiceHandle h = VoiceHandle::unpack(voice);
    if (!e.active(h) && what != JAGE_AUDIO_SET_STOP) return 0;
    switch (what) {
        case JAGE_AUDIO_SET_STOP: e.stop(h); return 1;
        case JAGE_AUDIO_SET_VOLUME_SCALE: if (value != nullptr) e.set_volume_scale(h, value[0]); return 1;
        case JAGE_AUDIO_SET_PITCH_SCALE: if (value != nullptr) e.set_pitch_scale(h, value[0]); return 1;
        case JAGE_AUDIO_SET_POSITION: if (value != nullptr) e.set_position(h, {value[0], value[1], value[2]}); return 1;
        case JAGE_AUDIO_SET_SEEK: if (value != nullptr) e.seek(h, static_cast<double>(value[0])); return 1;
        default: return 0;
    }
}

double control(std::uint32_t what, double value) {
    const std::lock_guard lock(mutex());
    Engine& e = engine();
    switch (what) {
        case JAGE_AUDIO_CONTROL_STOP_ALL: e.stop_all(); return 1;
        case JAGE_AUDIO_CONTROL_MAX_VOICES: if (value > 0) e.set_max_voices(static_cast<int>(value)); return e.impl().max_voices;
        case JAGE_AUDIO_CONTROL_REAL_VOICES: if (value > 0) e.set_real_voices(static_cast<int>(value)); return e.impl().real_voices;
        case JAGE_AUDIO_CONTROL_PAUSE: if (value >= 0) e.set_paused(value != 0); return e.paused() ? 1 : 0;
        case JAGE_AUDIO_CONTROL_TIME: return e.time();
        case JAGE_AUDIO_CONTROL_POOL: return static_cast<double>(e.pool_size());
        case JAGE_AUDIO_CONTROL_ROLL: {
            if (value < 0) {
                e.set_roll_source({});  // back to the groups' streams
                return 1;
            }
            const float r = static_cast<float>(value);
            e.set_roll_source([r] { return r; });
            return 1;
        }
        case JAGE_AUDIO_CONTROL_GROUP_VOICES: return e.active_voices(jage::core::saturate_cast<GroupId>(value));
        case JAGE_AUDIO_CONTROL_STOP_GROUP: return e.stop_group(jage::core::saturate_cast<GroupId>(value));
        case JAGE_AUDIO_CONTROL_USER_SERIAL: return static_cast<double>(e.user_volume_serial());
        case JAGE_AUDIO_CONTROL_RESET_USER: e.reset_user_volumes(); return 1;
        case JAGE_AUDIO_CONTROL_RESET: e.reset(); return 1;
        case JAGE_AUDIO_CONTROL_FRAME: (void)started(); e.frame(value); return 1;
        case JAGE_AUDIO_CONTROL_DSP_TIME: return e.impl().rate == 0 ? 0.0 : static_cast<double>(e.mixer_frames()) / e.impl().rate;
        case JAGE_AUDIO_CONTROL_RATE: return e.impl().rate;
        case JAGE_AUDIO_CONTROL_LISTENER_VOLUME: {
            if (value >= 0) e.set_listener_volume(static_cast<float>(value));
            return static_cast<double>(e.listener_volume());
        }
        case JAGE_AUDIO_CONTROL_CHANNELS: return e.mix_channels();
        case JAGE_AUDIO_CONTROL_OBJECTS: return static_cast<double>(e.objects().size());
        case JAGE_AUDIO_CONTROL_OBJECT_PLACES: return e.object_renderer().objects;
        case JAGE_AUDIO_CONTROL_HEAD_TRACKED: return e.head_tracked() ? 1 : 0;
        default: return 0;
    }
}

void listener(const float* pose, float volume, std::int32_t present) {
    const std::lock_guard lock(mutex());
    Listener l;
    if (pose != nullptr) {
        l.position = {pose[0], pose[1], pose[2]};
        l.rotation = {pose[3], pose[4], pose[5], pose[6]};
        l.velocity = {pose[7], pose[8], pose[9]};
    }
    l.volume = volume;
    engine().set_listener(l, present != 0);
}

void head_pose(const float* pose, std::int32_t in_listener) {
    const std::lock_guard lock(mutex());
    if (pose == nullptr) { engine().clear_head_pose(); return; }
    engine().set_head_pose(HeadPose{{pose[0], pose[1], pose[2], pose[3]}, {pose[4], pose[5], pose[6]}, in_listener != 0});
}

std::uint32_t track(const char* json, std::uint32_t length) {
    const std::lock_guard lock(mutex());
    Value doc;
    if (!parse(view(json, length), doc)) return 0;
    MusicTrackDesc t;
    std::string error;
    Engine& e = started();
    if (!track_from_json(doc, project_folder(), e.desc().clips, t, error)) { core::emit(core::Severity::Error, "audio", error); return 0; }
    return e.define_track(t);
}

double music(std::uint32_t what, std::uint32_t t, const char* stem, std::uint32_t length, float a, float b) {
    const std::lock_guard lock(mutex());
    Music& m = started().music();
    const std::string_view s = view(stem, length);
    switch (what) {
        case JAGE_AUDIO_MUSIC_PLAY: m.play(t, a); return 1;
        case JAGE_AUDIO_MUSIC_STOP: m.stop(a); return 1;
        case JAGE_AUDIO_MUSIC_STOP_NOW: m.stop_immediate(); return 1;
        case JAGE_AUDIO_MUSIC_STEM: m.set_stem_audible(s, a != 0, b); return 1;
        case JAGE_AUDIO_MUSIC_STEM_GAIN: return static_cast<double>(m.stem_gain(s));
        case JAGE_AUDIO_MUSIC_STEM_FADE: return static_cast<double>(m.stem_fade(s));
        case JAGE_AUDIO_MUSIC_STEM_TIME: return m.stem_time(s);
        case JAGE_AUDIO_MUSIC_STEM_PLAYING: return m.stem_playing(s) ? 1 : 0;
        case JAGE_AUDIO_MUSIC_CURRENT: return m.current();
        case JAGE_AUDIO_MUSIC_FADING: return m.fading() ? 1 : 0;
        case JAGE_AUDIO_MUSIC_STEMS: return static_cast<double>(m.active_stems());
        case JAGE_AUDIO_MUSIC_CURRENT_STEMS: return static_cast<double>(m.current_stems());
        case JAGE_AUDIO_MUSIC_NEXT: m.next(); return 1;
        case JAGE_AUDIO_MUSIC_CANCEL: m.cancel_transition(); return 1;
        case JAGE_AUDIO_MUSIC_BAR: return m.state().bar;
        case JAGE_AUDIO_MUSIC_BEAT: return m.state().beat;
        case JAGE_AUDIO_MUSIC_PHASE: return m.state().phase;
        case JAGE_AUDIO_MUSIC_SECONDS: return m.state().seconds;
        case JAGE_AUDIO_MUSIC_TRANSITION: return m.state().transition ? 1 : 0;
        case JAGE_AUDIO_MUSIC_UNTIL: return m.state().until;
        case JAGE_AUDIO_MUSIC_EVENTS: m.queue_events(a != 0); return 1;
        default: return 0;
    }
}

std::int32_t music_transition(std::uint32_t track, std::uint32_t sync, const char* marker, std::uint32_t length, float fade_out, float fade_in) {
    const std::lock_guard lock(mutex());
    if (sync > static_cast<std::uint32_t>(MusicSync::End)) return 0;
    return started().music().transition(track, {static_cast<MusicSync>(sync), std::string(view(marker, length)), std::max(0.0f, fade_out), std::max(0.0f, fade_in)}) ? 1 : 0;
}

std::int32_t music_stinger(std::uint64_t clip, const char* bus, std::uint32_t bus_length, float volume, std::uint32_t sync, const char* marker, std::uint32_t length, std::uint64_t frame) {
    const std::lock_guard lock(mutex());
    if (sync > static_cast<std::uint32_t>(MusicSync::End)) return 0;
    return started().music().stinger({clip_handle(clip), std::string(view(bus, bus_length)), volume, static_cast<MusicSync>(sync), std::string(view(marker, length)), frame}) ? 1 : 0;
}

std::uint32_t music_events(scripting::TextOutput out) {
    const std::lock_guard lock(mutex());
    core::json::Array events;
    const std::vector<MusicEvent> taken = engine().music().take_events();
    for (const MusicEvent& event : taken) events.push_back(music_event_value(event));
    return out.copy(core::json::write(Value(std::move(events))));
}

std::uint32_t say_line(const char* term, std::uint32_t length, const char* bus, std::uint32_t bus_length, float volume, JageWorld* world, std::uint64_t entity, const float* place) {
    {
        const std::lock_guard lock(mutex());
        (void)started();
    }
    LineOptions o;
    if (bus_length != 0) o.bus = std::string(view(bus, bus_length));
    o.volume = std::isfinite(volume) ? std::max(0.0f, volume) : 1.0f;
    if (world != nullptr && entity != 0) {
        o.world = scripting::world_of(world).id();
        o.entity = entity;
    }
    if (place != nullptr) {
        o.positional = true;
        o.position = {place[0], place[1], place[2]};
        if (place[4] > 0) { o.min_distance = std::max(0.01f, place[3]); o.max_distance = std::max(o.min_distance, place[4]); }
    }
    return say(view(term, length), o);
}

std::uint32_t line_of(std::uint32_t what, std::uint32_t line, std::uint64_t entity, float* out) {
    const std::lock_guard lock(mutex());
    VoiceOver& v = engine().voice_over();
    switch (what) {
        case JAGE_AUDIO_LINE_STOP: {
            const bool known = v.active(line);
            v.stop(line);
            return known ? 1 : 0;
        }
        case JAGE_AUDIO_LINE_STOP_ALL: v.stop_all(); return 1;
        case JAGE_AUDIO_LINE_STATE: {
            LineClock at;
            if (out == nullptr || !v.clock(line, at)) return 0;
            out[0] = static_cast<float>(at.seconds);
            out[1] = static_cast<float>(at.length);
            out[2] = at.started ? 1.0f : 0.0f;
            out[3] = at.silent ? 1.0f : 0.0f;
            return 1;
        }
        case JAGE_AUDIO_LINE_VISEMES: return out != nullptr && v.visemes(line, std::span<float, assets::kVisemeCount>(out, assets::kVisemeCount)) ? 1 : 0;
        case JAGE_AUDIO_LINE_EVENTS: v.queue_events(line != 0); return 1;
        case JAGE_AUDIO_LINE_OF: return v.line_of(entity);
        default: return 0;
    }
}

std::uint32_t lines_text(scripting::TextOutput out, std::uint32_t events) {
    const std::lock_guard lock(mutex());
    VoiceOver& v = engine().voice_over();
    if (events == 0) return out.copy(core::json::write(lines_value(v)));
    core::json::Array list;
    const std::vector<LineEvent> taken = v.take_events();
    for (const LineEvent& e : taken) list.push_back(line_event_value(e));
    return out.copy(core::json::write(Value(std::move(list))));
}

std::uint64_t source_play(JageWorld* world, std::uint64_t entity, std::uint64_t clip, float volume, double delay) {
    const std::lock_guard lock(mutex());
    if (world == nullptr) return 0;
    ecs::World& w = scripting::world_of(world);
    const ecs::Entity e{static_cast<std::uint32_t>(entity), static_cast<std::uint32_t>(entity >> 32)};
    const AudioSource* s = w.get_read<AudioSource>(e);
    if (s == nullptr) return 0;
    PlaybackParams p;
    p.bus = std::string(schema::intern_text(s->bus));
    p.loop = false;
    p.spatial = s->spatial_blend > 0 ? SpatialMode::ThreeD : SpatialMode::TwoD;
    p.spatial_blend = s->spatial_blend;
    p.priority = s->priority;
    p.min_distance = s->min_distance;
    p.max_distance = s->max_distance;
    p.rolloff = static_cast<Rolloff>(s->rolloff);
    p.doppler = s->doppler_level;
    p.spread = s->spread;
    p.stereo_pan = s->stereo_pan;
    p.reverb_send = s->reverb_send;
    p.occludable = s->occludable;
    p.ignore_pause = s->ignore_listener_pause;
    PlayOptions o;
    // the call's position serves only an entity gone by the frame's read, which places an attached world's one-shot
    if (const scene::LocalToWorld* l = w.get_read<scene::LocalToWorld>(e)) o.position = l->position();
    o.volume_scale = (s->mute ? 0.0f : s->volume) * volume;
    o.pitch_scale = std::max(0.01f, s->pitch);
    if (const auto* fx = w.get_read<AudioSourceEffects>(e)) source_effects(*fx, o.effects);
    o.delay = delay;
    o.hold = attached(w);
    Engine& eng = started();
    ClipRef c = clip_handle(clip);
    if (c == nullptr) c = source_clip(w, s->clip.id);
    source_shot_check(w, entity, *s, c != nullptr);
    const VoiceHandle v = eng.play(c, p, o);
    if (v.valid() && o.hold) (void)source_shot(w, entity, v);
    return v.packed();
}

double source_state(JageWorld* world, std::uint64_t entity, std::uint32_t what) {
    const std::lock_guard lock(mutex());
    if (world == nullptr) return 0;
    ecs::World& w = scripting::world_of(world);
    const VoiceHandle v = source_voice(w, entity);
    if (what == 0) return engine().voice(v).time;
    const ecs::Entity e{static_cast<std::uint32_t>(entity), static_cast<std::uint32_t>(entity >> 32)};
    const AudioSource* s = w.get_read<AudioSource>(e);
    return engine().active(v) || (s != nullptr && source_pending(w, entity, *s)) || source_shot_playing(w, entity) ? 1 : 0;
}

std::int32_t source_pause(JageWorld* world, std::uint64_t entity, std::uint32_t op) {
    const std::lock_guard lock(mutex());
    return world != nullptr ? source_hold(scripting::world_of(world), entity, op) : 0;
}

std::uint32_t stats_json(scripting::TextOutput out) {
    const std::lock_guard lock(mutex());
    const std::string text = core::json::write(stats_value());
    return out.copy(text);
}

std::int32_t parameter_define(const char* name, std::uint32_t length, float min, float max, float value) {
    const std::lock_guard lock(mutex());
    const ParamId id = engine().define_parameter(ParameterDesc{std::string(view(name, length)), min, max, value});
    return id == kNoParameter ? -1 : static_cast<std::int32_t>(id);
}

std::int32_t parameter_set(const char* name, std::uint32_t length, float value, float seconds) {
    const std::lock_guard lock(mutex());
    return engine().set_parameter(view(name, length), value, static_cast<double>(seconds)) ? 1 : 0;
}

double parameter_get(const char* name, std::uint32_t length, std::uint32_t what) {
    const std::lock_guard lock(mutex());
    const Engine& e = engine();
    const ParamId id = e.find_parameter(view(name, length));
    if (id == kNoParameter) return std::numeric_limits<double>::quiet_NaN();
    const ParameterState s = e.parameter_state(id);
    switch (what) {
        case JAGE_AUDIO_PARAM_VALUE: return static_cast<double>(s.value);
        case JAGE_AUDIO_PARAM_MIXER: return static_cast<double>(s.mixer);
        case JAGE_AUDIO_PARAM_MIN: return static_cast<double>(s.min);
        case JAGE_AUDIO_PARAM_MAX: return static_cast<double>(s.max);
        case JAGE_AUDIO_PARAM_DEFAULT: return static_cast<double>(s.default_value);
        default: return std::numeric_limits<double>::quiet_NaN();
    }
}

std::uint32_t parameters_text(scripting::TextOutput out) {
    const std::lock_guard lock(mutex());
    const std::string text = core::json::write(parameters_value());
    return out.copy(text);
}

std::uint32_t environment_json(scripting::TextOutput out) {
    const std::lock_guard lock(mutex());
    const std::string text = core::json::write(environment_value(engine()));
    return out.copy(text);
}

std::uint32_t zones_at(double x, double y, double z, std::uint64_t* entities, float* weights, std::uint32_t capacity) {
    const std::lock_guard lock(mutex());
    thread_local ZoneFold fold;
    engine().zones_at(Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}, fold);
    for (std::uint32_t i = 0; i < fold.zones.size() && i < capacity; ++i) {
        if (entities != nullptr) entities[i] = fold.zones[i].entity;
        if (weights != nullptr) weights[i] = fold.zones[i].weight;
    }
    return static_cast<std::uint32_t>(fold.zones.size());
}

std::uint64_t room_at(double x, double y, double z, float* weight) {
    const std::lock_guard lock(mutex());
    std::uint32_t room = 0, second = 0;
    float w = 1;
    const Engine::Impl& m = engine().impl();
    (void)resolve_room(m.env, Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}, room, second, w, m.zone_depth, m.zone_depth_user);
    if (weight != nullptr) *weight = room != 0 ? w : 0.0f;
    return room != 0 && room - 1 < m.env.rooms.size() ? m.env.rooms[room - 1].entity : 0;
}

std::uint32_t path_json(scripting::TextOutput out, double x, double y, double z) {
    const std::lock_guard lock(mutex());
    PathResult path;
    engine().path_to(Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}, path);
    return out.copy(core::json::write(path_value(engine().environment(), path)));
}

std::uint32_t surface_mix(std::uint32_t count, const float* weights, const std::uint32_t* cues, const float* gains,
                          float moisture, std::uint32_t* ids, float* levels) {
    if (!count || count > 4 || !weights || !cues || !gains || !ids || !levels) return 0;
    std::array<SurfaceLayer, 4> layers{};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto j = i * 3;
        layers[i] = {weights[i], {cues[j], gains[j]}, {cues[j + 1], gains[j + 1]}, {cues[j + 2], gains[j + 2]}};
    }
    const auto mix = mix_surface({layers.data(), count}, moisture);
    for (std::uint32_t i = 0; i < mix.count; ++i) {
        ids[i] = mix.voices[i].id;
        levels[i] = mix.voices[i].gain;
    }
    return mix.count;
}

std::int64_t chat(JageWorld* world, std::uint32_t operation, std::int32_t value, double seconds, const char* device, std::uint32_t length) {
    namespace v = jage::audio;
    if (operation == 6) {
        auto settings = v::voice_settings();
        settings.activity = (value & 1) != 0;
        settings.mute = (value & 2) != 0;
        settings.threshold = static_cast<float>(std::clamp(seconds, 0.0, 1.0));
        v::set_voice_settings(settings);
        return 1;
    }
    auto* session = world ? replication::session_of(scripting::world_of(world)) : nullptr;
    if (!session || !session->client()) return 0;
    switch (operation) {
        case 0:
            if (value) v::start_voice(*session, std::string(view(device, length)));
            else v::start_voice(*session, std::unique_ptr<v::Microphone>{});
            break;
        case 1: v::stop_voice(*session); return 1;
        case 2: v::voice_frame(*session, seconds, value != 0); break;
        case 3: return v::voice_stats(*session, value).speaking;
        case 4: return static_cast<std::int64_t>(v::voice_stats(*session, value).bytes);
        case 5: return static_cast<std::int64_t>(v::voice_stats(*session, value).concealed);
        case 7: v::set_voice_replay_buffer(*session, value, seconds); return 1;
        default: return 0;
    }
    return static_cast<std::int64_t>(v::voice_stats(*session).input);
}

std::uint32_t devices_text(scripting::TextOutput output) {
    return output.copy(core::json::write(microphone_list()));
}

std::uint32_t voice_replay_pieces_text(scripting::TextOutput output, JageWorld* world, std::int32_t player) {
    auto* session = world ? replication::session_of(scripting::world_of(world)) : nullptr;
    if (!session || !session->client()) return output.copy("[]");
    const std::vector<jage::audio::VoicePiece> pieces = jage::audio::voice_replay_pieces(*session, player);
    if (pieces.empty()) return output.copy("[]");
    core::json::Array list;
    for (const jage::audio::VoicePiece& p : pieces) {
        core::json::Object o;
        o.emplace_back("speaker", static_cast<std::int64_t>(p.speaker));
        o.emplace_back("start_frame", static_cast<std::int64_t>(p.start_frame));
        o.emplace_back("frame_count", static_cast<std::int64_t>(p.frame_count));
        o.emplace_back("seconds", p.seconds);
        o.emplace_back("loudness", static_cast<double>(p.loudness));
        list.emplace_back(std::move(o));
    }
    return output.copy(core::json::write(Value(std::move(list))));
}

std::uint64_t voice_replay_play(JageWorld* world, std::int32_t player, std::uint32_t start_frame, std::uint32_t frame_count, std::uint64_t entity, const char* bus, std::uint32_t bus_length, float volume, float min_distance, float max_distance) {
    auto* session = world ? replication::session_of(scripting::world_of(world)) : nullptr;
    if (!session || !session->client()) return 0;
    {
        const std::lock_guard lock(mutex());
        (void)started();
    }
    jage::audio::VoiceReplayOptions opt;
    opt.bus = std::string(view(bus, bus_length));
    opt.volume = volume;
    opt.min_distance = min_distance;
    opt.max_distance = max_distance;
    const ecs::Entity e{static_cast<std::uint32_t>(entity), static_cast<std::uint32_t>(entity >> 32)};
    return jage::audio::replay_voice(*session, player, start_frame, frame_count, e, opt).packed();
}

std::uint32_t surface_event(JageWorld* world, SurfaceEventDesc& d) {
    const std::lock_guard lock(mutex());
    if (world == nullptr) return play_surface_event(d);
    raise_surface_event(scripting::world_of(world), d);
    return 1;
}

bool surface_kind_of(std::uint32_t kind, SurfaceKind& out) {
    if (kind >= kSurfaceKinds) return false;
    out = static_cast<SurfaceKind>(kind);
    return true;
}

std::uint32_t surface_load(std::uint64_t table) {
    const std::lock_guard lock(mutex());
    std::string error;
    if (load_surface_table(project_folder(), table, error)) return 1;
    core::emit(core::Severity::Error, "audio", "SurfaceSounds.Load: " + error);
    return 0;
}

std::uint32_t surface_play(JageWorld* world, std::uint32_t kind, const char* surface, std::uint32_t surface_len, const float* position, float strength, float moisture) {
    SurfaceEventDesc d;
    if (!surface_kind_of(kind, d.kind)) return 0;
    const std::string_view name = view(surface, surface_len);
    d.contact.include(name.empty() ? schema::StringId{} : schema::intern(name), 1);
    if (position != nullptr) d.position = Vec3{position[0], position[1], position[2]};
    d.strength = strength;
    d.moisture = moisture;
    return surface_event(world, d);
}

std::uint32_t surface_play_hit(JageWorld* world, std::uint32_t kind, const JagePhysicsHit* hit, float strength, float moisture) {
    SurfaceEventDesc d;
    if (!surface_kind_of(kind, d.kind) || hit == nullptr || (world != nullptr && !physics::script_may_query(scripting::world_of(world)))) return 0;
    physics::Hit h;
    h.entity = ecs::Entity::from_id(hit->collider);
    h.body = ecs::Entity::from_id(hit->body);
    h.distance = hit->distance;
    h.point = {hit->point_x, hit->point_y, hit->point_z};
    h.normal = {hit->normal_x, hit->normal_y, hit->normal_z};
    h.stable_id = hit->stable_id;
    h.chunk = hit->chunk;
    d.contact = world != nullptr ? surface_contact_of_material(physics::material_of(scripting::world_of(world), h).material) : SurfaceContact{};
    d.position = Vec3{h.point.x, h.point.y, h.point.z};
    d.strength = strength;
    d.moisture = moisture;
    return surface_event(world, d);
}

std::uint32_t surface_contact(JageWorld* world, double x, double y, double z, std::uint64_t* surfaces, float* weights, std::uint32_t capacity) {
    if (world == nullptr || !physics::script_may_query(scripting::world_of(world))) return 0;
    const SurfaceContact c = surface_contact_at(scripting::world_of(world), Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)});
    for (std::uint32_t i = 0; i < c.count && i < capacity; ++i) {
        if (surfaces != nullptr) surfaces[i] = c.surface[i].hash;
        if (weights != nullptr) weights[i] = c.weight[i];
    }
    return c.count;
}

std::uint32_t surface_list(scripting::TextOutput out) {
    SurfaceTable t;
    core::json::Array ids;
    if (surface_table(0, t)) for (const SurfaceDesc& s : t.surfaces) ids.emplace_back(s.id);
    return out.copy(core::json::write(Value(std::move(ids))));
}

std::int32_t effect_set(std::uint32_t bus, const char* effect, std::uint32_t effect_len, const char* param, std::uint32_t param_len, float value, double seconds) {
    const std::lock_guard lock(mutex());
    Engine& e = started();
    if (bus >= e.impl().buses.size()) return 0;
    return e.set_effect(bus, view(effect, effect_len), view(param, param_len), value, std::isfinite(seconds) && seconds > 0 ? seconds : 0.0) ? 1 : 0;
}

std::int32_t effect_get(std::uint32_t bus, const char* effect, std::uint32_t effect_len, const char* param, std::uint32_t param_len, float* out) {
    if (out == nullptr) return 0;
    const std::lock_guard lock(mutex());
    Engine& e = started();
    if (bus >= e.impl().buses.size()) return 0;
    const float v = e.effect(bus, view(effect, effect_len), view(param, param_len));
    if (std::isnan(v)) return 0;
    *out = v;
    return 1;
}

std::int32_t bus_effects_set(std::uint32_t b, const char* json, std::uint32_t length) {
    Value doc;
    if (!parse(view(json, length), doc)) return 0;
    std::vector<EffectDesc> effects;
    std::string error;
    if (!effects_from_json(doc, effects, error)) { core::emit(core::Severity::Error, "audio", "AudioEffects.Define: " + error); return 0; }
    const std::lock_guard lock(mutex());
    Engine& e = started();
    if (b >= e.impl().buses.size()) return 0;
    BusDesc d = e.impl().buses[b].desc;
    d.parent = e.impl().buses[b].parent > 0 ? e.impl().buses[static_cast<std::size_t>(e.impl().buses[b].parent)].desc.id : std::string();
    d.effects = std::move(effects);
    (void)e.define_bus(d);
    return 1;
}

// impulse responses loading on the clip worker for ImpulseResponse.Load, by handle
struct IrLoad {
    std::uint64_t handle = 0;
    std::uint32_t rate = 0;
    bool done = false;
    std::shared_ptr<const ImpulseResponse> ir;
};
std::mutex& ir_mutex() { static auto* m = new std::mutex(); return *m; }
std::vector<IrLoad>& ir_loads() { static auto* v = new std::vector<IrLoad>(); return *v; }

std::uint64_t ir_load(std::uint64_t asset) {
    if (asset == 0) return 0;
    std::uint32_t rate = 0;
    {
        const std::lock_guard lock(mutex());
        rate = started().impl().rate;
    }
    const std::string project = project_folder();
    if (project.empty() || rate == 0) return 0;
    static std::atomic<std::uint64_t> next{0};
    const std::uint64_t handle = ++next;
    {
        const std::lock_guard lock(ir_mutex());
        ir_loads().push_back(IrLoad{handle, rate, false, nullptr});
    }
    post_clip_job([handle, project, asset, rate] {
        std::shared_ptr<const ImpulseResponse> ir = load_impulse_response(project, asset, {}, rate);
        if (ir != nullptr && ir->spectra == nullptr) core::emit(core::Severity::Warning, "audio", "ImpulseResponse.Load: " + ir->error);
        const std::lock_guard lock(ir_mutex());
        for (IrLoad& l : ir_loads())
            if (l.handle == handle) { l.ir = std::move(ir); l.done = true; }
    });
    return handle;
}

std::int32_t ir_info(std::uint64_t handle, float* out) {
    const std::lock_guard lock(ir_mutex());
    for (const IrLoad& l : ir_loads()) {
        if (l.handle != handle) continue;
        if (!l.done) return 1;
        if (l.ir == nullptr || l.ir->spectra == nullptr) return 0;
        if (out != nullptr) {
            out[0] = static_cast<float>(static_cast<double>(l.ir->frames) / l.rate);
            out[1] = static_cast<float>(l.ir->channels);
        }
        return 2;
    }
    return 0;
}

void ir_release(std::uint64_t handle) {
    const std::lock_guard lock(ir_mutex());
    std::erase_if(ir_loads(), [handle](const IrLoad& l) { return l.handle == handle; });
}

void surface_moisture_set(float moisture) { set_surface_moisture(moisture); }
float surface_moisture_get() { return surface_moisture(); }

void fill(JageApi& t) {
    t.voice_chat = &chat;
    t.voice_devices = &scripting::TextCalls<&devices_text>::snapshot;
    t.voice_replay_pieces = &scripting::TextCalls<&voice_replay_pieces_text>::snapshot;
    t.voice_replay = &voice_replay_play;
    t.audio_surface_mix = &surface_mix;
    t.audio_surface_load = &surface_load;
    t.audio_surface_play = &surface_play;
    t.audio_surface_play_hit = &surface_play_hit;
    t.audio_surface_contact_at = &surface_contact;
    t.audio_surface_list = &scripting::TextCalls<&surface_list>::copy;
    t.audio_surface_list_snapshot = &scripting::TextCalls<&surface_list>::snapshot;
    t.audio_surface_moisture_set = &surface_moisture_set;
    t.audio_surface_moisture_get = &surface_moisture_get;
    t.audio_environment = &scripting::TextCalls<&environment_json>::copy;
    t.audio_environment_snapshot = &scripting::TextCalls<&environment_json>::snapshot;
    t.audio_zones_at = &zones_at;
    t.audio_room_at = &room_at;
    t.audio_path_snapshot = &scripting::TextCalls<&path_json>::snapshot;
    t.audio_effect_set = &effect_set;
    t.audio_effect_get = &effect_get;
    t.audio_bus_effects_set = &bus_effects_set;
    t.audio_ir_load = &ir_load;
    t.audio_ir_info = &ir_info;
    t.audio_ir_release = &ir_release;
    t.audio_available = &available;
    t.audio_clip_load = &clip_load;
    t.audio_clip_load_memory = &clip_load_memory;
    t.audio_clip_load_file = &clip_load_file;
    t.audio_clip_create = &clip_create;
    t.audio_clip_data = &clip_data;
    t.audio_clip_info = &clip_info_of;
    t.audio_clip_release = &clip_release;
    t.audio_clip_asset = &clip_asset;
    t.audio_bus = &bus;
    t.audio_bus_duck = &bus_duck;
    t.audio_bus_set = &bus_set;
    t.audio_bus_get = &bus_get;
    t.audio_bus_find = &bus_find;
    t.audio_user_volume = &user_volume;
    t.audio_mixer = &mixer;
    t.audio_snapshot = &snapshot;
    t.audio_group = &group;
    t.audio_group_find = &group_find;
    t.audio_play = &play;
    t.audio_play_clip = &play_clip;
    t.audio_play_stream = &play_stream;
    t.audio_stream_underruns = &stream_underruns;
    t.audio_voice_get = &voice_get;
    t.audio_voice_set = &voice_set;
    t.audio_control = &control;
    t.audio_listener = &listener;
    t.audio_head_pose = &head_pose;
    t.audio_track = &track;
    t.audio_music = &music;
    t.audio_music_transition = &music_transition;
    t.audio_music_stinger = &music_stinger;
    t.audio_music_events = &scripting::TextCalls<&music_events>::snapshot;
    t.audio_say = &say_line;
    t.audio_line = &line_of;
    t.audio_lines = &scripting::TextCalls<&lines_text>::snapshot;
    t.audio_source_play = &source_play;
    t.audio_source_state = &source_state;
    t.audio_source_pause = &source_pause;
    t.audio_stats = &scripting::TextCalls<&stats_json>::copy;
    t.audio_stats_snapshot = &scripting::TextCalls<&stats_json>::snapshot;
    t.audio_parameter_define = &parameter_define;
    t.audio_parameter_set = &parameter_set;
    t.audio_parameter_get = &parameter_get;
    t.audio_parameters = &scripting::TextCalls<&parameters_text>::copy;
    t.audio_parameters_snapshot = &scripting::TextCalls<&parameters_text>::snapshot;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace

void link_abi() noexcept {}

}  // namespace jage::audio
