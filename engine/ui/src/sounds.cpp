#include "jage/ui/sounds.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/audio/director_lock.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"

namespace jage::ui {
namespace {

// The load of one clip reference, started by the first who asks; its fields are the cache mutex's.
struct ClipLoad {
    audio::ClipRef clip;
    std::string error;
    bool done = false, asked = false, warned = false;  // done: the load returned; asked: a play wanted it
};

struct SoundCache {
    std::mutex mutex;
    UiSoundAssetResolver resolver;
    std::map<std::string, audio::ClipRef, std::less<>> registered;
    std::map<std::string, std::shared_ptr<ClipLoad>, std::less<>> loads;
    jobs::Counter running;
    std::atomic<std::int64_t> total_played{0};
};

SoundCache& cache() {
    static auto* instance = new SoundCache();
    return *instance;
}

std::string_view trim_ws(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// A load ends when its clip is made: one that still derives is not there yet, one that did not derive did not load.
bool ended(ClipLoad& load) {
    if (!load.done || load.clip == nullptr) return load.done;
    const audio::ClipState state = audio::clip_state(*load.clip);
    if (state == audio::ClipState::Failed) {
        (void)audio::wait_clip(load.clip, load.error);
        load.clip = nullptr;
    }
    return state != audio::ClipState::Pending;
}

// The one word about a clip that did not load once a play asked for it; empty: nothing to say.
std::string first_word(ClipLoad& load, std::string_view clip_ref) {
    if (!ended(load) || load.clip != nullptr || !load.asked || std::exchange(load.warned, true)) return {};
    return "theme sound \"" + std::string(clip_ref) + "\" did not resolve" + (load.error.empty() ? std::string() : ": " + load.error);
}

// `whole`: back only once the clip is derived too; a job leaves that to the audio's clip worker and blocks no worker of the pool.
void run_load(ClipLoad& load, const std::string& clip_ref, const UiSoundLoad& source, bool whole) {
    std::string error, word;
    audio::ClipRef clip = source.load ? source.load(error) : nullptr;
    if (clip == nullptr) {
        std::string_view file = clip_ref;
        if (file.starts_with("file://")) file.remove_prefix(7);
        std::string file_error;
        if (platform::exists(file)) clip = audio::load_clip_file(file, audio::ClipPolicy{}, file_error);
        if (error.empty()) error = std::move(file_error);
    }
    if (audio::ClipRef made = clip; whole && made != nullptr) (void)audio::wait_clip(made, error);
    {
        const std::lock_guard lock(cache().mutex);
        load.clip = std::move(clip);
        load.error = std::move(error);
        load.done = true;
        word = first_word(load, clip_ref);
    }
    if (!word.empty()) core::emit(core::Severity::Warning, "ui", word);
}

// The reference's load, started if there is none; `again`: one more try for a clip that did not load and no play missed yet.
std::shared_ptr<ClipLoad> load_of(std::string_view clip_ref, bool again) {
    SoundCache& c = cache();
    auto load = std::make_shared<ClipLoad>();
    UiSoundAssetResolver resolver;
    {
        const std::lock_guard lock(c.mutex);
        std::shared_ptr<ClipLoad>& held = c.loads[std::string(clip_ref)];
        if (held != nullptr && !(again && ended(*held) && held->clip == nullptr && !held->warned)) return held;
        held = load;
        resolver = c.resolver;
    }
    UiSoundLoad source = resolver ? resolver(clip_ref) : UiSoundLoad{};
    if (source.here || !jobs::started()) {
        run_load(*load, std::string(clip_ref), source, true);
        return load;
    }
    jobs::JobDesc d;
    d.name = "ui-sound-load";
    d.subsystem = "ui";
    d.background = true;
    d.signal = &c.running;
    d.fn = [load, ref = std::string(clip_ref), source = std::move(source)] { run_load(*load, ref, source, false); };
    jobs::run(std::move(d));
    return load;
}

audio::PlaybackParams ui_playback_params(std::string bus) {
    audio::PlaybackParams params;
    params.bus = std::move(bus);
    params.loop = false;
    params.spatial = audio::SpatialMode::TwoD;
    params.spatial_blend = 0.0f;
    params.ignore_pause = true;
    params.reverb_send = 0.0f;
    return params;
}

}  // namespace

std::string_view ui_sound_event_name(UiSoundEvent event) noexcept {
    switch (event) {
        case UiSoundEvent::Focus: return "focus";
        case UiSoundEvent::Press: return "press";
        case UiSoundEvent::Confirm: return "confirm";
        case UiSoundEvent::Cancel: return "cancel";
    }
    return "focus";
}

bool parse_ui_sound_event(std::string_view name, UiSoundEvent& out) noexcept {
    name = trim_ws(name);
    if (name == "focus") { out = UiSoundEvent::Focus; return true; }
    if (name == "press") { out = UiSoundEvent::Press; return true; }
    if (name == "confirm") { out = UiSoundEvent::Confirm; return true; }
    if (name == "cancel") { out = UiSoundEvent::Cancel; return true; }
    return false;
}

void set_ui_sound_asset_resolver(UiSoundAssetResolver resolver) {
    SoundCache& c = cache();
    const std::lock_guard lock(c.mutex);
    c.resolver = std::move(resolver);
    c.loads.clear();
}

void register_ui_sound_clip(std::string_view name, audio::ClipRef clip) {
    if (name.empty()) return;
    SoundCache& c = cache();
    const std::lock_guard lock(c.mutex);
    const std::string key(name);
    if (clip == nullptr) {
        c.registered.erase(key);
        return;
    }
    c.registered[key] = std::move(clip);
    c.loads.erase(key);
}

void unregister_ui_sound_clip(std::string_view name) {
    if (name.empty()) return;
    SoundCache& c = cache();
    const std::lock_guard lock(c.mutex);
    c.registered.erase(std::string(name));
}

void clear_ui_sound_cache() {
    SoundCache& c = cache();
    const std::lock_guard lock(c.mutex);
    c.loads.clear();
}

void wait_ui_sounds() {
    SoundCache& c = cache();
    jobs::wait(c.running);
    std::vector<audio::ClipRef> clips;
    {
        const std::lock_guard lock(c.mutex);
        for (const auto& [ref, load] : c.loads) if (load->clip != nullptr) clips.push_back(load->clip);
    }
    std::string ignored;
    for (audio::ClipRef& clip : clips) (void)audio::wait_clip(clip, ignored);
}

void prewarm_ui_sound(std::string_view clip_ref, audio::Engine* target) {
    clip_ref = trim_ws(clip_ref);
    if (clip_ref.empty() || clip_ref == "none") return;
    audio::Engine& eng = target != nullptr ? *target : audio::engine();
    {
        const std::lock_guard dir_lock(audio::director_mutex());
        if (eng.running() && eng.group(eng.find_group(clip_ref)) != nullptr) return;
    }
    {
        SoundCache& c = cache();
        const std::lock_guard lock(c.mutex);
        if (c.registered.contains(clip_ref)) return;
    }
    (void)load_of(clip_ref, true);
}

std::string resolve_ui_sound_bus(audio::Engine& eng, std::string_view requested_bus) {
    const std::string_view req = trim_ws(requested_bus);
    if (!req.empty() && req != "default") {
        if (eng.find_bus(req) >= audio::kMaxBuses) {
            audio::BusDesc desc;
            desc.id = std::string(req);
            (void)eng.define_bus(desc);
        }
        return std::string(req);
    }
    if (eng.find_bus(kDefaultUiSoundBus) < audio::kMaxBuses) return std::string(kDefaultUiSoundBus);
    audio::BusDesc desc;
    desc.id = std::string(kDefaultUiSoundBus);
    (void)eng.define_bus(desc);
    return std::string(kDefaultUiSoundBus);
}

audio::VoiceHandle play_ui_sound(std::string_view clip_ref, std::string_view requested_bus,
                                 UiSoundStats* stats, audio::Engine* target) {
    clip_ref = trim_ws(clip_ref);
    if (clip_ref.empty() || clip_ref == "none") return {};
    JAGE_PROFILE_ZONE("ui.sound", "ui");
    if (stats != nullptr) ++stats->events;

    audio::Engine& eng = target != nullptr ? *target : audio::engine();
    {
        const std::lock_guard dir_lock(audio::director_mutex());
        if (!eng.running()) return {};
        const audio::GroupId existing_id = eng.find_group(clip_ref);
        if (const auto* existing = eng.group(existing_id)) {
            const std::string bus = resolve_ui_sound_bus(eng, requested_bus);
            const auto& p = existing->params;
            audio::VoiceHandle voice;
            if (p.bus == bus && p.spatial == audio::SpatialMode::TwoD && p.ignore_pause && !p.loop) {
                voice = eng.play(existing_id);
            } else {
                audio::SoundGroupDesc desc = *existing;
                desc.id = "jage.ui.theme." + bus + "." + desc.id;
                desc.params.bus = bus;
                desc.params.loop = false;
                desc.params.spatial = audio::SpatialMode::TwoD;
                desc.params.spatial_blend = 0.0f;
                desc.params.ignore_pause = true;
                desc.params.reverb_send = 0.0f;
                const audio::GroupId override_id = eng.define_group(desc);
                if (override_id != 0) voice = eng.play(override_id);
            }
            if (stats != nullptr) {
                ++stats->cache_hits;
                if (voice.valid()) ++stats->played;
            }
            if (voice.valid()) {
                const std::int64_t total = cache().total_played.fetch_add(1, std::memory_order_relaxed) + 1;
                core::counter("ui.sounds.played", "ui", total);
            }
            return voice;
        }
    }

    audio::ClipRef clip;
    std::shared_ptr<ClipLoad> load;
    bool before = false;  // the clip was there, or known to be missing, before this play
    {
        SoundCache& c = cache();
        const std::lock_guard lock(c.mutex);
        if (const auto it = c.registered.find(clip_ref); it != c.registered.end()) clip = it->second;
        else if (const auto held = c.loads.find(clip_ref); held != c.loads.end() && ended(*held->second)) load = held->second;
        before = clip != nullptr || load != nullptr;
    }
    if (clip == nullptr) {
        if (load == nullptr) load = load_of(clip_ref, false);
        std::string word;
        bool missing = false;
        {
            const std::lock_guard lock(cache().mutex);
            load->asked = true;
            if (ended(*load)) {
                clip = load->clip;
                missing = clip == nullptr;
            }
            word = first_word(*load, clip_ref);
        }
        if (!word.empty()) core::emit(core::Severity::Warning, "ui", word);
        if (stats != nullptr && missing) ++stats->missing;
    }
    if (stats != nullptr && !before) ++stats->cache_misses;
    if (clip == nullptr) return {};
    if (stats != nullptr && before) ++stats->cache_hits;

    const std::lock_guard dir_lock(audio::director_mutex());
    if (!eng.running()) return {};
    const std::string bus = resolve_ui_sound_bus(eng, requested_bus);
    const audio::VoiceHandle voice = eng.play(clip, ui_playback_params(bus));
    if (voice.valid()) {
        if (stats != nullptr) ++stats->played;
        const std::int64_t total = cache().total_played.fetch_add(1, std::memory_order_relaxed) + 1;
        core::counter("ui.sounds.played", "ui", total);
    }
    return voice;
}

}  // namespace jage::ui
