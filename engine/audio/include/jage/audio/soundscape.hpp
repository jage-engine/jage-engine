#pragma once

#include <cstdint>
#include <memory>

#include "jage/audio/audio.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

namespace jage::animation { struct AnimationEvents; }

namespace jage::audio {

struct AmbientLayer {
    schema::StringId group{};
    float gain = 1;
    float weight = 1;
};

struct AmbientEmitter {
    schema::Buffer<AmbientLayer> layers;
    schema::Buffer<schema::Vec2> distance;
    schema::Buffer<schema::Vec2> hours;
    schema::EntityRef region{}, zone{};
    schema::StringId event{};
    std::uint32_t max_emitters = 2;
    float interval_min = 4, interval_max = 12;
    float radius = 0;
};

struct CharacterSoundCue {
    schema::StringId event{}, group{};
    float gain = 1;
};

struct CharacterSoundProfile {
    schema::Buffer<CharacterSoundCue> cues;
    schema::StringId foot_marker{};
    float water_depth = -1;
    float swim_depth = 1.2f;
    float stride = 0.8f;
    float swim_cycle = 1.333333f, sprint_cycle = 1;
    float sprint_speed = 4;
    schema::StringId event_name{};
    std::uint32_t event_serial = 0;
};

struct SoundscapeStats {
    std::uint32_t emitters = 0, beds = 0, shots = 0, characters = 0, missing = 0, triggered = 0;
    float hour = 0;
};

// One reader per world. The editor can override the sky and audition a cue without changing the scene.
class Soundscape {
public:
    explicit Soundscape(ecs::World& world);
    ~Soundscape();
    Soundscape(const Soundscape&) = delete;
    Soundscape& operator=(const Soundscape&) = delete;
    void clock(std::uint64_t step, std::uint32_t hz);
    SoundscapeStats frame(Vec3 listener, double seconds, float hour = -1, ecs::Entity character = {}, std::string_view event = {});
    // Wades for a character's steps in water; false on dry ground and for a profile without a wade cue, whose steps the surface table plays.
    bool water_steps(ecs::Entity entity, std::uint32_t count);
    void queue_markers(ecs::Entity entity, const animation::AnimationEvents& events);
    void queue_signal(ecs::Entity entity, schema::StringId name);
    void clear();
private:
    struct State;
    std::unique_ptr<State> state_;
};

// A fixed step's animation markers of a character with a CharacterSoundProfile, played by the world's next frame; a step it took before is
// dropped. The player's system player.foot_events hands them over, since AnimationEvents holds the last step's alone.
void queue_character_markers(ecs::World& world, ecs::Entity entity, const animation::AnimationEvents& events);
// The start or the end of a part of a movement modifier or a state, played by the world's next frame. The player hands over animation::signals_shown, each once,
// so no step is asked for; the starts and ends in AnimationEvents belong to the simulation, which tells them again after a correction.
void queue_character_signal(ecs::World& world, ecs::Entity entity, schema::StringId name);

// Preview settings apply only to the attached edit world and leave its components untouched.
SoundscapeStats preview_soundscape(ecs::World& world, float hour, ecs::Entity character, std::string_view event);

}  // namespace jage::audio

JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AmbientLayer, "AmbientLayer");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AmbientEmitter, "AmbientEmitter");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::CharacterSoundCue, "CharacterSoundCue");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::CharacterSoundProfile, "CharacterSoundProfile");
