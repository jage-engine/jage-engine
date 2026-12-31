#pragma once
#include <cstdint>

#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

// The audio components (manual chapter 30, "Components"); Unity's AudioSource and AudioListener map onto them, its AudioReverbZone onto AudioZone.
namespace jage::audio {

struct AudioClipAssetTag { static constexpr std::string_view name = "audio"; };
struct SoundGroupAssetTag { static constexpr std::string_view name = "sound_group"; };
struct MixerAssetTag { static constexpr std::string_view name = "audio_mixer"; };
struct SurfaceTableAssetTag { static constexpr std::string_view name = "surface_table"; };
struct EffectChainAssetTag { static constexpr std::string_view name = "effect_chain"; };
struct ImpulseResponseAssetTag { static constexpr std::string_view name = "impulse_response"; };

enum class SourceRolloff : std::uint8_t { Logarithmic = 0, Linear = 1, Custom = 2 };

// A sound in the world; `playing` and `play_serial` are simulation data the audio engine follows and never writes.
struct AudioSource {
    schema::AssetRef<AudioClipAssetTag> clip{};
    schema::AssetRef<SoundGroupAssetTag> group{};  // a sound group plays instead of the clip, with its limits and variations
    schema::StringId bus{};
    float volume = 1;
    float pitch = 1;
    bool loop = false;
    bool play_on_awake = true;       // starts at the audio system's first enabled read with a clip or group; playing stays the game's
    bool mute = false;
    bool playing = false;
    std::uint32_t play_serial = 0;   // every increment restarts it (AudioSource.Play)
    std::int32_t priority = 128;
    float spatial_blend = 0;         // 0 2D, 1 3D
    float stereo_pan = 0;
    float min_distance = 1;
    float max_distance = 500;
    SourceRolloff rolloff = SourceRolloff::Logarithmic;
    float doppler_level = 1;
    float spread = 0;
    float reverb_send = 1;
    bool occludable = false;
    bool ignore_listener_pause = false;
};

enum class SourceEffectType : std::uint8_t { LowPass = 0, HighPass = 1, ReverbSend = 2, Echo = 3, Distortion = 4, Chorus = 5 };
inline constexpr std::uint32_t kMaxSourceEffects = 8;
// One effect of a source's chain; each type reads its own fields.
struct SourceEffect {
    SourceEffectType type = SourceEffectType::LowPass;
    bool bypass = false;
    float mix = 1;                   // 0 dry to 1 wet
    float cutoff_hz = 1000;          // LowPass, HighPass
    float resonance = 0.7071f;       // LowPass, HighPass: the filter's Q
    float send = 1;                  // ReverbSend: times AudioSource::reverb_send
    float time_ms = 300;             // Echo
    float feedback = 0.4f;           // Echo
    float damping_hz = 8000;         // Echo
    bool ping_pong = false;          // Echo, a stereo clip
    bool hard = false;               // Distortion: a hard clip instead of tanh
    float drive_db = 12;             // Distortion
    float tone_hz = 12000;           // Distortion
    float level_db = 0;              // Distortion
    float rate_hz = 0.8f;            // Chorus
    float depth_ms = 2;              // Chorus
    float delay_ms = 12;             // Chorus
    float chorus_feedback = 0;       // Chorus
};

// Beside an AudioSource: the effects each of its voices runs, in order (manual 30, "Effects on one source"); the first 8 apply.
struct AudioSourceEffects {
    schema::Buffer<SourceEffect, 2> effects;
};

// The ears of the world: the enabled one with the highest priority hears.
struct AudioListener {
    float volume = 1;
    std::int32_t priority = 0;
};

enum class ReverbPreset : std::uint8_t { Off = 0, Generic, Room, Bathroom, Hallway, Cave, Arena, Hangar, Forest, City, Mountains, Underwater, User };

enum class AudioShape : std::uint8_t { Box = 0, Sphere = 1, Collider = 2 };
enum class ZoneFalloff : std::uint8_t { Smooth = 0, Linear = 1 };
// The behaviours a zone enables, bits of AudioZone::behaviours.
enum ZoneBehaviour : std::uint32_t { kZoneReverb = 1, kZoneFilter = 2, kZoneSnapshot = 4, kZoneAmbience = 8, kZoneBusVolumes = 16, kZoneSurfaces = 32 };
inline constexpr std::uint32_t kMaxZoneBusVolumes = 8;
struct ZoneBusVolume {
    schema::StringId bus{};
    float volume_db = 0;
};

// A volume where the listener hears differently (manual 30, "Audio zones"); overlapping zones blend by priority and weight.
struct AudioZone {
    AudioShape shape = AudioShape::Box;
    schema::Vec3 size{10, 4, 10};    // box edges in the entity's space, times the world scale
    float radius = 5;                // sphere, times the largest scale axis
    float blend = 1;                 // metres inside the surface over which the zone rises from 0 to 1
    ZoneFalloff falloff = ZoneFalloff::Smooth;
    std::int32_t priority = 0;
    std::uint32_t behaviours = 0;    // ZoneBehaviour bits
    ReverbPreset reverb = ReverbPreset::Generic;  // Off: silences the reverbs under it and takes no slot
    float decay = 1.5f;              // User: RT60 seconds
    float wet_db = -6;               // User: return level
    float damping = 0.5f;            // User
    float pre_delay = 0.01f;         // User
    schema::StringId filter_bus{};   // empty: master
    float lowpass_hz = 0;            // 0: off
    float highpass_hz = 0;           // 0: off
    float gain_db = 0;
    schema::StringId snapshot{};
    float snapshot_weight = 1;
    schema::AssetRef<SoundGroupAssetTag> ambience{};
    float ambience_volume = 1;
    schema::Buffer<ZoneBusVolume, kMaxZoneBusVolumes> bus_volumes;
    schema::StringId surface_override{};  // surface events inside it play this surface where the zone's weight is 0.5 or more
    float surface_volume_db = 0;     // surface events at full weight
    float surface_lowpass_hz = 0;    // 0: off
    float surface_pitch = 1;
    schema::AssetRef<EffectChainAssetTag> chain{};  // Reverb: an effect chain document that replaces the preset (a convolution room)
};

// On an entity whose AudioZone has Reverb: the zone is a room, its reverb is the room's (manual 30, "Rooms and portals").
struct AudioRoom {
    float wall_transmission_db = -80;  // what passes straight through its walls; -80 and below is silence
    float wall_lowpass_hz = 0;         // 0: the voice's occluded_lowpass_hz
    float arrival_send = 1;            // how much of the sound arriving through portals excites this room's reverb
};

// An opening between two rooms: a rectangle in the entity's xy plane, +z its front; `open` is the game's.
struct AudioPortal {
    schema::Vec2 size{1, 2};
    float depth = 0.3f;                // the wall's thickness; the room lookup probes half of it to each side
    schema::EntityRef front_room{};    // empty: the room found at the probe point; none there: outside
    schema::EntityRef back_room{};
    float open = 1;                    // 0 closed to 1 open
    float open_db = 0;
    float closed_db = -24;
    float closed_lowpass_hz = 1200;
    float min_distance = 1;            // reach of a room's reverb heard through it (logarithmic)
    float max_distance = 25;
};

// Where a character's steps come from (manual 30, "Surface table and events").
enum class FootstepSource : std::uint8_t { Stride = 0, Contacts = 1, Events = 2 };
// Surface sounds the engine raises for this entity: steps, landings; contact events need the project's surface table.
struct SurfaceFootsteps {
    FootstepSource source = FootstepSource::Stride;
    float walk_stride = 0.7f;        // metres per step at or below the motor's walk speed (Stride)
    float run_stride = 1.1f;         // metres per step above it
    schema::StringId event{};        // the animation event that is a step (Events)
    float volume = 1;
    schema::AssetRef<SurfaceTableAssetTag> table{};  // empty: the project's table
};

// Geometry that blocks sound until the physics row's colliders answer the ray queries: a box in the entity's frame.
struct AudioOccluder {
    schema::Vec3 center{};
    schema::Vec3 size{1, 1, 1};
    std::uint32_t layers = 0xFFFFFFFFu;
};

// Bounce-ray environment probing around the listener (SilentFuture's audio library's EnvironmentProber): enclosure drives the reverb.
struct AudioEnvironmentProbe {
    float distance = 30;
    std::int32_t ray_count = 16;
    std::int32_t rays_per_frame = 4;
    float smoothing = 0.8f;
    std::uint32_t layers = 0xFFFFFFFFu;
};

void link_components() noexcept;

}  // namespace jage::audio

JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioSource, "AudioSource");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::SourceEffect, "SourceEffect");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioSourceEffects, "AudioSourceEffects");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioListener, "AudioListener");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::ZoneBusVolume, "ZoneBusVolume");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioZone, "AudioZone");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioRoom, "AudioRoom");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioPortal, "AudioPortal");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::SurfaceFootsteps, "SurfaceFootsteps");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioOccluder, "AudioOccluder");
JAGE_SCHEMA_TRAITS_NAMED(jage::audio::AudioEnvironmentProbe, "AudioEnvironmentProbe");
