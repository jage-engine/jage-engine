#include "jage/framework/feedback.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/director_lock.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/sounds.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace jage::framework {
namespace {
namespace audio = jage::audio;
namespace platform = jage::platform;

struct Sound { std::string_view event, id; double frequency, end; int ms; };
constexpr std::array sounds_table{
    Sound{"move", "jage.ui.move", 530, 710, 55},
    Sound{"tick", "jage.ui.tick", 950, 880, 32},
    Sound{"open", "jage.ui.open", 330, 660, 130},
    Sound{"back", "jage.ui.back", 620, 340, 96},
    Sound{"confirm", "jage.ui.confirm", 560, 840, 110},
    Sound{"error", "jage.ui.error", 235, 155, 150}
};

audio::ClipRef synthesize(const Sound& sound) {
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    const int count = sound.ms * 48;
    pcm.samples.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / count;
        const double phase = 6.283185307179586 * i / pcm.sample_rate * (sound.frequency + 0.5 * (sound.end - sound.frequency) * t);
        const double envelope = std::min(t * 20, 1.0) * (1 - t) * (1 - t);
        pcm.samples.push_back(static_cast<float>(0.18 * envelope * std::sin(phase)));
    }
    std::string error;
    auto clip = audio::make_clip(pcm, audio::ClipFormat::Float32, sound.id, error);
    if (!clip) jage::core::emit(jage::core::Severity::Warning, "framework", error);
    return clip;
}

void play_group(std::string_view name, std::string_view requested_bus) {
    const auto builtin = std::ranges::find(sounds_table, name, &Sound::id);
    if (builtin == sounds_table.end()) {
        (void)jage::ui::play_ui_sound(name, requested_bus);
        return;
    }
    const std::lock_guard lock(audio::director_mutex());
    auto& engine = audio::engine();
    if (!engine.running()) return;
    const std::string bus = jage::ui::resolve_ui_sound_bus(engine, requested_bus);
    auto group = engine.find_group(name);
    audio::SoundGroupDesc desc;
    if (const auto* existing = engine.group(group)) {
        const auto& p = existing->params;
        if (p.bus == bus && p.spatial == audio::SpatialMode::TwoD && p.ignore_pause && !p.loop) {
            engine.play(group);
            return;
        }
        desc = *existing;
        desc.id = "jage.ui.override." + bus + "." + desc.id;
    } else {
        auto clip = synthesize(*builtin);
        if (!clip) return;
        desc.id = name;
        desc.variations.push_back(audio::Variation{std::move(clip)});
    }
    desc.params.bus = bus;
    desc.params.loop = false;
    desc.params.spatial = audio::SpatialMode::TwoD;
    desc.params.spatial_blend = 0;
    desc.params.ignore_pause = true;
    desc.params.reverb_send = 0;
    group = engine.define_group(desc);
    if (group) engine.play(group);
}
}  // namespace

Feedback::Feedback() : play([this](std::string_view name) { play_group(name, bus_); }), gamepad([] {
    const auto cls = platform::detected_device_class();
    return cls >= platform::DeviceClass::GamepadGeneric ? platform::active_gamepad() : platform::kNoGamepad;
}), rumble(platform::set_gamepad_rumble) {}

Feedback::~Feedback() { stop(); }

void Feedback::request(Cue cue, const Sounds& screen, const jage::ui::Element* element) {
    if (pending_ && priority_ >= cue) return;
    const auto& sound = sounds_table[static_cast<std::size_t>(cue)];
    group_ = sound.id;
    bus_.clear();
    if (element != nullptr) {
        if (const jage::ui::Document* doc = element->document()) {
            const bool mapped = cue == Cue::Move || cue == Cue::Confirm || cue == Cue::Back;
            const jage::ui::UiSoundEvent ev = cue == Cue::Move ? jage::ui::UiSoundEvent::Focus : cue == Cue::Confirm ? jage::ui::UiSoundEvent::Confirm : jage::ui::UiSoundEvent::Cancel;
            if (mapped && doc->sound_declared(*element, ev)) {
                const std::string_view clip = doc->sound_for(*element, ev);
                group_ = clip.empty() ? std::string("none") : std::string(clip);
            }
            bus_ = std::string(doc->sound_bus_for(*element));
        }
    }
    if (auto it = sounds.find(sound.event); it != sounds.end()) group_ = it->second;
    if (auto it = screen.find(sound.event); it != screen.end()) group_ = it->second;
    if (element) {
        const auto key = "sound-" + std::string(sound.event);
        auto it = element->attributes().find(key);
        if (it == element->attributes().end() && (cue == Cue::Confirm || cue == Cue::Tick))
            it = element->attributes().find(cue == Cue::Confirm ? "sound-click" : "sound-change");
        if (it != element->attributes().end()) group_ = it->second;
    }
    pending_ = true;
    priority_ = cue;
}

void Feedback::stop() {
    if (remaining_ > 0) rumble(pad_, 0, 0);
    remaining_ = 0;
    pending_ = false;
}

void Feedback::update(float seconds, bool vibration, bool reduce) {
    if (remaining_ > 0) {
        if (!vibration || seconds >= remaining_ || gamepad() != pad_) {
            rumble(pad_, 0, 0);
            remaining_ = 0;
        } else remaining_ -= seconds;
    }
    if (!pending_) return;
    pending_ = false;
    if (!group_.empty() && group_ != "none") play(group_);
    if (!vibration || (priority_ != Cue::Confirm && priority_ != Cue::Error)) return;
    pad_ = gamepad();
    if (pad_ == platform::kNoGamepad) return;
    const bool error = priority_ == Cue::Error;
    remaining_ = error ? 0.14f : 0.065f;
    const float gain = reduce ? 0.5f : 1.0f;
    rumble(pad_, gain * (error ? 0.32f : 0.10f), gain * (error ? 0.16f : 0.22f));
}
}  // namespace jage::framework
