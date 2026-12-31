#pragma once
#include <optional>

#include "jage/audio/audio.hpp"
#include "jage/sequencer/evaluator.hpp"

namespace jage::assets { class Database; }

JAGE_FP_STRICT_BEGIN
namespace jage::sequencer {

struct AudioItem {
    std::int64_t start_ns = 0, end_ns = INT64_MAX, offset_ns = 0;
    audio::ClipRef sound;
    audio::GroupId group = 0;
    audio::TrackId music = 0;
    std::string snapshot;
    audio::PlaybackParams params;
    float fade = 0, volume = 1;
    bool positioned = false, master = false;
};

[[nodiscard]] std::optional<std::int64_t> voice_time(const audio::VoiceState& voice, std::int64_t start_ns, std::int64_t offset_ns);

class AudioTrack {
public:
    AudioTrack() = default;
    AudioTrack(const AudioTrack&) = delete;
    AudioTrack& operator=(const AudioTrack&) = delete;
    ~AudioTrack();
    [[nodiscard]] bool prepare(audio::Engine& engine, std::vector<AudioItem> items, std::string& error);
    [[nodiscard]] bool prepare_document(audio::Engine& engine, assets::Database* db, const core::json::Value& track,
                                        bool audio_clock, std::string& error);
    [[nodiscard]] bool automate(std::string_view bus, tween::KeyTrack volume);
    void evaluate(Interval move, double rate = 1, audio::Vec3 position = {});
    [[nodiscard]] std::optional<std::int64_t> master_time() const;
    [[nodiscard]] audio::VoiceHandle voice(std::size_t index) const;
    [[nodiscard]] bool has_master() const noexcept { return master_.has_value(); }
    [[nodiscard]] bool pending() const;
    void suspend();
    void pause_preview();
    void stop();

private:
    struct Cue {
        AudioItem item;
        audio::VoiceHandle voice{};
        float pitch = 1;
        bool measured = false;  // the end follows the sound's length, which a clip still loading lacks
    };
    void silence();
    void play(Cue& cue, Interval move, double rate, audio::Vec3 position);
    audio::Engine* engine_ = nullptr;
    std::vector<Cue> cues_;
    std::optional<std::size_t> master_;
    std::optional<audio::BusId> bus_;
    tween::KeyTrack volume_;
    std::string bus_name_;
    std::optional<audio::TrackId> music_before_;
    std::optional<std::string> snapshot_before_;
    float previous_ = 1;
    bool realtime_ = false, paused_ = false, wrote_volume_ = false;
    const Cue* music_ = nullptr;
    const Cue* snapshot_ = nullptr;
};

}  // namespace jage::sequencer
JAGE_FP_STRICT_END
