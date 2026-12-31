#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/audio/audio.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"

namespace jage::replication { class Session; }

namespace jage::audio {

struct VoiceSpeaker {
    std::int32_t player = 0;
    std::uint32_t seat = 0;
    float volume = 1;
    float range = 25;
    bool mute = false;
    bool radio = false;
};

struct VoiceSettings {
    bool activity = false;
    bool mute = false;
    float threshold = 0.02f;
    std::array<float, 4> volume{1, 1, 1, 1};
    std::array<bool, 4> muted{};
    std::string device;
};

enum class InputState : std::int32_t { Off, Pending, Ready, Denied, Unavailable };
struct InputDevice { std::string id, name; };

class Microphone {
public:
    virtual ~Microphone() = default;
    virtual InputState state() = 0;
    virtual std::uint32_t rate() const = 0;
    virtual std::size_t read(std::span<float> mono) = 0;
};

struct VoiceStats {
    InputState input = InputState::Off;
    std::uint64_t packets = 0, bytes = 0, concealed = 0;
    bool speaking = false;
};

struct VoiceReport {
    std::uint64_t world;
    std::int32_t player;
    bool local;
    VoiceStats stats;
};
[[nodiscard]] std::vector<VoiceReport> voice_report();
[[nodiscard]] std::vector<InputDevice> microphones();
[[nodiscard]] std::unique_ptr<Microphone> open_microphone(const std::string& id);
[[nodiscard]] VoiceSettings voice_settings();
void set_voice_settings(const VoiceSettings& settings);

// A null source joins as a listener. Only the device overload opens a microphone.
void start_voice(jage::replication::Session& client, std::unique_ptr<Microphone> source);
void start_voice(jage::replication::Session& client, const std::string& device = {});
void stop_voice(jage::replication::Session& client);
void voice_frame(jage::replication::Session& client, double seconds, bool push);
[[nodiscard]] VoiceStats voice_stats(jage::replication::Session& client, std::int32_t player = 0);

inline constexpr double kDefaultVoiceReplaySeconds = 60.0;
inline constexpr double kMaxVoiceReplaySeconds = 120.0;

struct VoicePiece {
    std::int32_t speaker = 0;         // admitted player connection id
    std::uint32_t start_frame = 0;    // wire voice sequence of the first 20 ms frame (identical across clients)
    std::uint32_t frame_count = 0;    // number of 20 ms frames in the piece
    double seconds = 0;               // frame_count * 0.020
    float loudness = 0;               // RMS amplitude in [0, 1]
};

struct VoiceReplayOptions {
    std::string bus;                  // empty: master
    float volume = 1.0f;
    float min_distance = 1.0f;
    float max_distance = 25.0f;
    bool occludable = true;
    float reverb_send = 1.0f;
};

// Opt-in in-memory ring buffer per admitted speaker (player 0: every admitted speaker; seconds <= 0 opts out and clears).
void set_voice_replay_buffer(jage::replication::Session& client, std::int32_t player, double seconds);
[[nodiscard]] double voice_replay_buffer(jage::replication::Session& client, std::int32_t player = 0);
[[nodiscard]] std::vector<VoicePiece> voice_replay_pieces(jage::replication::Session& client, std::int32_t player = 0);
[[nodiscard]] jage::audio::VoiceHandle replay_voice(
    jage::replication::Session& client,
    std::int32_t speaker,
    std::uint32_t start_frame,
    std::uint32_t frame_count,
    jage::ecs::Entity entity,
    const VoiceReplayOptions& options = {});

}  // namespace jage::audio

JAGE_SCHEMA_TRAITS_NAMED(jage::audio::VoiceSpeaker, "VoiceSpeaker");
