#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/device.hpp"
#include "jage/audio/dsp.hpp"
#include "jage/audio/effect_chain.hpp"
#include "jage/audio/head.hpp"
#include "jage/audio/objects.hpp"
#include "jage/audio/spatial.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"

namespace jage::ecs {
class World;
}  // namespace jage::ecs

namespace jage::scene {
class Document;
}  // namespace jage::scene

// The audio subsystem (manual chapter 30): the director on the game thread, the mixer on the device's real-time thread.
namespace jage::platform { class ResolvedRoot; }

namespace jage::audio {

// ---------- clips ----------

enum class ClipFormat : std::uint8_t { Pcm16 = 0, Adpcm = 1, Float32 = 2, Opus = 3, VorbisStream = 4, WavStream = 5 };

class Clip;
using ClipRef = std::shared_ptr<const Clip>;

struct ClipInfo {
    std::string name;
    ClipFormat format = ClipFormat::Pcm16;
    std::uint32_t rate = 0;
    std::uint32_t channels = 0;  // 1, 2, or a bed's 6 (5.1) and 8 (7.1); every other count is mixed down when the clip is made
    std::uint64_t frames = 0;
    std::uint64_t bytes = 0;     // the encoded size in memory
    std::uint64_t asset = 0;     // the project asset it was loaded from, 0 for a clip made in code
    std::uint64_t runtime_id = 0;  // a clip made in code: its runtime asset id while a script handle holds it (manual 30, "C# surface")
    [[nodiscard]] std::uint64_t id() const noexcept { return asset != 0 ? asset : runtime_id; }
    [[nodiscard]] double seconds() const noexcept { return rate == 0 ? 0 : static_cast<double>(frames) / rate; }
    [[nodiscard]] bool streamed() const noexcept { return format == ClipFormat::Opus || format == ClipFormat::VorbisStream || format == ClipFormat::WavStream; }
};

// Encodes PCM into a runtime clip, a bed channel by channel; Opus resamples to 48 kHz.
[[nodiscard]] ClipRef make_clip(const assets::AudioClip& pcm, ClipFormat format, std::string_view name, std::string& error);
// A derived blob (JAGESND2) as it comes from the derivation cache; an ADPCM blob brings its seek states, none is decoded here.
[[nodiscard]] ClipRef make_clip(const assets::AudioBlob& blob, std::string_view name, std::string& error);
[[nodiscard]] ClipRef make_clip(assets::AudioBlob&& blob, std::string_view name, std::string& error);  // takes the blob's bytes
[[nodiscard]] const ClipInfo& clip_info(const Clip& clip JAGE_LIFETIMEBOUND) noexcept;
// Decodes a clip back to float PCM (AudioClip.GetData, tests).
[[nodiscard]] bool clip_samples(const Clip& clip, assets::AudioClip& out, std::string& error);
// Reads a window of `frames` starting at `offset` into `out` (`frames * clip.channels` floats, zero-padded past the end).
[[nodiscard]] bool clip_read_samples(const Clip& clip, std::uint64_t offset, std::uint32_t frames, float* out, std::string& error);

// How an asset becomes a clip: effects in memory as ADPCM (or PCM16), anything longer than `stream_seconds` streamed as Opus.
struct ClipPolicy {
    ClipFormat memory_format = ClipFormat::Adpcm;
    double stream_seconds = 10;
    std::uint32_t opus_bitrate = 96000;
    bool keep_in_memory = false;
};
// How long a one-shot waits for an off-frame clip read before it is dropped as too late; loops wait until ready.
inline constexpr double kOneShotPendingLimitSeconds = 0.10;
// Loads a project's audio asset by id (assets.manifest.json, the source decoded once, the derivation cached under cache/derived).
[[nodiscard]] ClipRef load_clip_asset(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy, std::string& error);
[[nodiscard]] ClipRef load_clip_file(std::string_view path, const ClipPolicy& policy, std::string& error);
// A clip as a document names it, by asset id (16 hex digits) or by its path under assets/, shared while anything holds it; any thread may load.
[[nodiscard]] ClipRef load_clip_ref(std::string_view project, std::string_view ref, const ClipPolicy& policy, std::string& error);
// Off-frame clip loads: return a ready cached clip or a pending clip whose read and decode run on the clip worker.
[[nodiscard]] ClipRef load_clip_asset_async(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy);
[[nodiscard]] ClipRef load_clip_file_async(std::string_view path, const ClipPolicy& policy);
// Reads what the first clip load of the bound project reads once, the asset manifest and a built game's clip table, ahead of that load.
void prepare_clip_loads();
// The script host keeps its published asset records alive until it binds another database or null.
void bind_clip_assets(const assets::Database* database);
// Prewarms audio clips, sound groups and effect chains named by a streamed chunk or scene document on the clip worker.
void prewarm_assets(std::string_view project, std::span<const std::uint64_t> ids);
void prewarm_document(std::string_view project, const scene::Document& doc);
// Loads an Ogg Vorbis or WAV file at run time without derivation: short files decoded in memory, long files streamed directly.
[[nodiscard]] ClipRef load_runtime_clip_file(std::string_view path, const ClipPolicy& policy, std::string& error);
// A built game's derived clips (manual 30, "Clips in a built game"): `jage build` derives each into the pack and names it here.
inline constexpr std::string_view kClipTablePath = "cache/audio/clips.json";
// A built game's impulse responses: each source file under assets/ to the derived JAGEIR01 blob it ships in its place.
inline constexpr std::string_view kImpulseResponseTablePath = "cache/audio/impulse_responses.json";
// The blob a built game ships for an impulse response's source file (absolute, or relative to `root`); empty when none.
[[nodiscard]] std::string impulse_response_blob(std::string_view root, std::string_view file);
// Derives a clip file the way its load does, into `cache`; `key` is the blob's derivation key.
[[nodiscard]] bool derive_clip_file(std::string_view path, const ClipPolicy& policy, assets::DerivationCache& cache, core::Sha256& key, std::string& error, assets::AudioHeader* playback = nullptr);
// An audio asset's load type, "load_type" of its settings: decompress_on_load (the default) plays the form the clip policy derives,
// in memory or as an Opus stream; compressed_in_memory and streaming play its Ogg Vorbis source from its own bytes (manual 30).
enum class ClipLoadType : std::uint8_t { DecompressOnLoad, CompressedInMemory, Streaming };
[[nodiscard]] bool clip_load_type(const core::json::Value& settings, ClipLoadType& out, std::string& error);
// Resolve an audio asset's settings into a copy of the project policy and its source load type.
[[nodiscard]] bool clip_settings(const core::json::Value& settings, ClipPolicy& policy, ClipLoadType& load, std::string& error);
// A file such a load type plays: Ogg Vorbis of one or two channels; else false with the reason.
[[nodiscard]] bool check_source_clip(std::string_view path, std::string& error, assets::AudioHeader* playback = nullptr);
// The table names each derived blob and each shipped source, with the dimensions of the clip as played.
using ClipHeaders = std::map<std::string, assets::AudioHeader, std::less<>>;
[[nodiscard]] std::string clip_table_json(const ClipPolicy& policy, const std::map<std::string, core::Sha256, std::less<>>& clips,
                                          const std::set<std::string, std::less<>>& sources, const ClipHeaders& playback = {});
// True when the cached clip table of the mounted build at `root` lists `rel_asset_path` (with or without an "assets/" prefix).
[[nodiscard]] bool clip_table_has(std::string_view root, std::string_view rel_asset_path);
// Clips whose load decoded and encoded them since the process started (a cache miss): 0 in a built game.
[[nodiscard]] std::uint64_t clips_derived_at_load() noexcept;
// The thread (platform::current_thread_id) of the latest such encode: the clip worker's, never a loading thread's; 0 before any.
[[nodiscard]] std::uint64_t clip_encoder_thread() noexcept;
// A pending clip can report its dimensions before the worker makes it playable.
enum class ClipState : std::uint8_t { Ready, Pending, Failed };
[[nodiscard]] ClipState clip_state(const Clip& clip) noexcept;
// The clip to play: `clip` itself when it never was pending, the derived one once ready (with `clip`'s ids), null while pending or failed.
[[nodiscard]] ClipRef settled_clip(const ClipRef& clip);
// Blocks until a pending clip is made and puts the made clip into `clip` (tools and tests; a game frame never waits).
[[nodiscard]] bool wait_clip(ClipRef& clip, std::string& error);

// ---------- authoring model ----------

// The documents *.mixer.json, *.soundgroup.json and *.music.json under a project's assets (manual chapter 30, "Documents").

using BusId = std::uint32_t;    // 0 is the master bus
using GroupId = std::uint32_t;  // 0: none
using TrackId = std::uint32_t;  // 0: none
constexpr BusId kMasterBus = 0;
constexpr std::uint32_t kMaxBuses = 64;

// One contact can span four surfaces, each between two moisture stops.
struct SurfaceCue {
    std::uint32_t id = 0;
    float gain = 1;
};
struct SurfaceLayer {
    float weight = 1;
    SurfaceCue dry, damp, wet;
};
struct SurfaceMix {
    std::array<SurfaceCue, 8> voices{};
    std::uint32_t count = 0;
};
[[nodiscard]] SurfaceMix mix_surface(std::span<const SurfaceLayer> layers, float moisture) noexcept;

struct DuckRule {
    std::string target;      // the bus that is pulled down while a voice plays on the bus carrying the rule
    float duck_to = 0.3f;    // gain the target reaches
    float attack = 0.08f;    // seconds to reach it
    float hold = 0.2f;       // seconds it holds after the trigger fell silent
    float release = 0.6f;    // seconds back to full gain
};

struct LoudnessWindow {
    bool enabled = false;
    float height_db = 40, rise = 0, fall = 1;  // seconds to travel one height
    bool operator==(const LoudnessWindow&) const = default;
};
[[nodiscard]] bool window_from_json(const core::json::Value& doc, LoudnessWindow& out, std::string& error);
[[nodiscard]] core::json::Value window_to_json(const LoudnessWindow& window);

struct LoudnessState {
    LoudnessWindow settings;
    std::optional<float> top_db;
    int hidden = 0;
};

struct BusDesc {
    std::string id;          // stable key: user volumes and snapshots name buses by it
    std::string parent;      // empty: under the master bus ("master" names the master itself)
    float volume = 1;        // authored gain
    std::vector<DuckRule> ducks;
    float lowpass_hz = 0;    // 0: off
    float highpass_hz = 0;   // 0: off
    std::vector<EffectDesc> effects;  // inserts before its fader, at most kMaxChainEffects (manual 30, "Effect chains")
    bool bypass_window = false;
};

// ---------- parameters ----------

// Named audio parameters with a range and default (manual 30, "Parameters"): a set's target is ramped to per block by its mixer frame.
using ParamId = std::uint32_t;
constexpr ParamId kNoParameter = 0xFFFFFFFFu;
constexpr std::uint32_t kMaxParameters = 64;
constexpr std::uint32_t kMaxCurvePoints = 8;

struct ParameterDesc {
    std::string name;
    float min = 0, max = 1;
    float value = 0;               // the default
};
struct ParameterState {
    std::string name;
    float min = 0, max = 1, default_value = 0;
    float value = 0;               // the last target set (the director's value: snapshots and voice gains read it)
    float mixer = 0;               // where the mixer's ramp stood at the end of its last block
    bool weather = false;          // one of the weather's (kWeatherParameters), defined by the engine
};

// A piecewise-linear curve over a parameter: held at the first and last point's value outside them.
struct CurveKey { float x = 0, y = 0; };
struct ParameterCurve {
    std::string parameter;         // empty: no binding
    std::vector<CurveKey> points;  // by x, at most kMaxCurvePoints
    [[nodiscard]] bool bound() const noexcept { return !parameter.empty() && !points.empty(); }
    [[nodiscard]] float evaluate(float x) const noexcept;
};
// "points": [[x, y], ...] under "parameter"; false with the reason for unsorted, non-finite or more than kMaxCurvePoints points.
[[nodiscard]] bool curve_from_json(const core::json::Value& doc, ParameterCurve& out, std::string& error);
[[nodiscard]] core::json::Value curve_to_json(const ParameterCurve& curve);

// The weather's seven parameters at the listener (weather_source.cpp; manual 30, "Weather parameters" lists ranges and defaults).
inline constexpr const char* kWeatherRain = "weather.rain";
inline constexpr const char* kWeatherWind = "weather.wind";
inline constexpr const char* kWeatherGust = "weather.gust";
inline constexpr const char* kWeatherFog = "weather.fog";
inline constexpr const char* kSeaWaveHeight = "sea.wave_height";
inline constexpr const char* kSeaSurface = "sea.surface";
inline constexpr const char* kSeaBreaking = "sea.breaking";
[[nodiscard]] std::span<const ParameterDesc> weather_parameters() noexcept;
// weather.gust moves at most this much a second of the frame (0.48 percent of its range a 256-frame block at 48 kHz); the wind is not limited
inline constexpr float kGustRate = 0.9f;
inline constexpr float kRainRate = 0.9f;  // the same for weather.rain: a shower's rim is a step to a listener who passes it fast

// One snapshot (Unity's AudioMixerSnapshot) of bus dB and filters; with a `weight` curve a layer its parameter blends in (manual 30).
struct SnapshotEffect { std::string effect, param; float value = 0; };  // an effect parameter of the bus's chain the snapshot sets
struct SnapshotBus { std::string bus; float volume_db = 0; float lowpass_hz = 0; float highpass_hz = 0; std::vector<SnapshotEffect> effects; };
struct Snapshot { std::string name; std::vector<SnapshotBus> buses; ParameterCurve weight; };

enum class SpatialMode : std::uint8_t { TwoD = 0, ThreeD = 1 };
enum class VoiceStealing : std::uint8_t { Oldest = 0, Quietest = 1, None = 2 };

struct Variation {
    ClipRef clip;
    float weight = 1;
    float pitch_min = 1, pitch_max = 1;
    float volume_min = 1, volume_max = 1;
};

// The playback parameters of a sound: a sound group's, or an AudioSource's own.
struct PlaybackParams {
    std::string bus;               // empty: master
    bool loop = false;
    SpatialMode spatial = SpatialMode::ThreeD;
    float spatial_blend = 1;       // 0 2D, 1 3D (Unity's spatialBlend); TwoD forces 0
    int priority = 128;            // 0..256, lower wins
    float min_distance = 1, max_distance = 25;
    Rolloff rolloff = Rolloff::Logarithmic;
    std::vector<CurvePoint> curve; // Custom rolloff
    float doppler = 0;             // 0..5
    float spread = 0;              // degrees
    float stereo_pan = 0;          // -1..1, 2D share
    float reverb_send = 1;         // share sent to the reverb
    bool occludable = true;
    float occluded_lowpass_hz = 1200;
    float occluded_volume = 0.6f;
    bool ignore_pause = false;     // keeps playing while the listener is paused (UI)
};

struct SoundGroupDesc {
    std::string id;
    std::vector<Variation> variations;
    PlaybackParams params;
    float min_retrigger = 0;       // seconds after a start in which plays are dropped
    int voice_limit = 8;
    VoiceStealing stealing = VoiceStealing::Oldest;
    ParameterCurve volume_curve;   // a gain factor over a parameter, evaluated per mixer block for every voice of the group
    ParameterCurve pitch_curve;    // a pitch factor over a parameter, the same way
    std::optional<float> loudness_db{};  // absent: outside the loudness window
    [[nodiscard]] const Variation* pick(float roll) const noexcept JAGE_LIFETIMEBOUND;  // weight-proportional; empty and zero-weight entries never win while another can
};

struct Stem {
    ClipRef clip;
    std::string id;
    bool start_audible = true;
    float volume = 1;
    ParameterCurve volume_curve{}; // a gain factor over a parameter, evaluated per mixer block
};
// The tempo from a bar on: bpm counts the beats a bar has (6/8: six beats at the eighths' tempo).
struct TempoChange { int bar = 1; double bpm = 120; int beats = 4; };
// A named place in a track: a beat of a bar (1.5: between the first and the second), or with bar 0 the seconds into the clip.
struct MusicMarker { std::string name; int bar = 0; double beat = 1; double seconds = 0; };
struct MusicTrackDesc {
    std::string id;
    std::string bus;
    std::vector<Stem> stems;       // they loop together; the first one's length is the loop's
    std::vector<TempoChange> tempo;  // by bar, the first from bar 1; empty: the track has no bars
    double offset = 0;             // seconds into the clip where bar 1 begins (a pickup before it)
    std::vector<MusicMarker> markers;
};
// Where a transition or a stinger falls: the next of these in the track that plays. Without one (no tempo, no such marker) it falls at once.
enum class MusicSync : std::uint8_t { Now = 0, Beat = 1, Bar = 2, Marker = 3, End = 4 };  // End: where the track's loop begins again
[[nodiscard]] std::string_view music_sync_name(MusicSync s) noexcept;
[[nodiscard]] bool parse_music_sync(std::string_view name, MusicSync& out) noexcept;
struct MusicBeat { int bar = 0, beat = 0; double seconds = 0; };  // the beat's own second in the clip; bar 0: before bar 1, or no tempo
[[nodiscard]] double music_seconds(const MusicTrackDesc& track, int bar, double beat = 1) noexcept;  // a beat's second in the clip
[[nodiscard]] MusicBeat music_beat(const MusicTrackDesc& track, double seconds) noexcept;             // the beat that sounds at a second of the clip
// The first such place at or after `seconds`, counted on over the loops of `length` seconds; infinity when the track has none.
[[nodiscard]] double music_next(const MusicTrackDesc& track, MusicSync sync, std::string_view marker, double seconds, double length) noexcept;
// Whether tempo, offset and markers make sense (bars ascending from 1, 1 to 1000 bpm, 1 to 64 beats, markers named and on a bar only with a tempo).
[[nodiscard]] bool check_music_time(const MusicTrackDesc& track, std::string& error);
struct MusicTransition {
    MusicSync sync = MusicSync::Bar;
    std::string marker{};          // MusicSync::Marker: its name, empty: any
    float fade_out = 0;            // seconds the old track fades from the transition on; 0: it ends there
    float fade_in = 0;             // seconds the new one fades in from its first sample; 0: it is there at once
};
struct MusicStinger {
    ClipRef clip{};
    std::string bus{};             // empty: the playing track's
    float volume = 1;
    MusicSync sync = MusicSync::Beat;
    std::string marker{};
    std::uint64_t frame = 0;       // an event's: on its very frame, whatever `sync` says; at once when that has passed
};
// A place of the music as the game gets it, ahead of its sound (manual 30, "Adaptive music").
enum class MusicEventKind : std::uint8_t { Beat = 0, Marker = 1, Track = 2 };  // Track: `track` begins, its bar 1 on this frame
struct MusicEvent {
    MusicEventKind kind = MusicEventKind::Beat;
    TrackId track = 0;
    int bar = 0, beat = 0;         // of a beat; of a marker the beat it lies in
    std::string marker;
    std::uint64_t frame = 0;       // on the music's clock, which stands during a pause and goes on over a change of the output
    double ahead = 0;              // seconds until the mixer reaches it; below 0 after a long frame
};
struct MusicState {
    TrackId track = 0, next = 0;   // next: a transition's track that has not begun
    int bar = 0, beat = 0;
    double phase = 0;              // 0 to 1 through the beat
    double seconds = 0;            // into the clip
    bool transition = false;       // one waits, `next` 0: to silence
    double until = -1;             // seconds to the transition; -1: none, or its clips are not ready
};
struct PlaylistDesc {
    std::vector<TrackId> tracks;
    float crossfade = 2;           // seconds between entries
    bool shuffle = false;
    bool repeat = true;
    float entry_seconds = 0;       // 0: an entry plays its longest stem once
};

[[nodiscard]] bool group_from_json(const core::json::Value& doc, std::string_view project, const ClipPolicy& policy, SoundGroupDesc& out, std::string& error);
[[nodiscard]] core::json::Value group_to_json(const SoundGroupDesc& group);
[[nodiscard]] bool track_from_json(const core::json::Value& doc, std::string_view project, const ClipPolicy& policy, MusicTrackDesc& out, std::string& error);
[[nodiscard]] core::json::Value track_to_json(const MusicTrackDesc& track);
[[nodiscard]] core::json::Value music_event_value(const MusicEvent& event);
[[nodiscard]] bool params_from_json(const core::json::Value& doc, PlaybackParams& out, std::string& error);

// ---------- voices ----------

// One interleaved block, its first frame and the mixer rate. The span lasts for the call.
using AudioGenerator = std::function<void(std::span<float>, std::uint64_t, std::uint32_t)>;

struct VoiceHandle {
    std::uint32_t index = 0;       // the pooled voice
    std::uint32_t generation = 0;  // 0: none
    [[nodiscard]] bool valid() const noexcept { return generation != 0; }
    [[nodiscard]] std::uint64_t packed() const noexcept { return static_cast<std::uint64_t>(generation) << 32 | index; }
    [[nodiscard]] static VoiceHandle unpack(std::uint64_t v) noexcept { return {static_cast<std::uint32_t>(v), static_cast<std::uint32_t>(v >> 32)}; }
    friend bool operator==(const VoiceHandle&, const VoiceHandle&) = default;
};

struct VoiceState {
    bool active = false, virtualized = false, looping = false;
    GroupId group = 0;
    double started_at = 0;         // engine time of the start
    double time = 0;               // seconds into the clip
    double length = 0;             // seconds of the clip
    float current_gain = 0;        // variation, scale, bus chain, user volumes, ducking and occlusion (the contract's CurrentGain)
    float duck_gain = 1;
    float occlusion_clarity = 1, occlusion_target = 1;
    float lowpass_hz = 0;          // the occlusion filter's cutoff, 0 while it is off
    float volume_scale = 1, pitch_scale = 1;
    float pitch = 1;               // rolled pitch times the pitch scale
    float distance_gain = 1;
    float parameter_gain = 1, parameter_pitch = 1;  // the group's curves at the director's parameter values
    Vec3 position{};
    bool real = false;             // holds a mixer voice
    std::uint64_t room = 0;        // the AudioRoom entity it stands in; 0 outside
    float path_length = 0;         // metres to the listener along its path; the straight distance in the listener's room
    float diffraction = 0;         // its path's diffraction share, 0 to 1
    std::uint32_t portals = 0;     // portals its path crosses
    bool through_walls = false;    // no chain within portal_depth reaches the listener
};

struct PlayOptions {
    Vec3 position{};
    Vec3 velocity{};
    float volume_scale = 1, pitch_scale = 1;
    double delay = 0;              // seconds from now, sample-accurate on the mixer's clock
    double start_time = 0;         // seconds into the clip
    bool hold = false;             // the mixer voice starts at start_held or in the next frame(), after the caller placed the voice
    bool fade_in = false;          // rise over kStopFade frames even from frame 0, mirror of stop
    bool loop = false;             // loops whatever the group's or the params' own setting (a zone's ambience)
    float lowpass_hz = 0;          // a low-pass of the voice's own (a zone's surface events); 0: off; the lower of it and occlusion's applies
    std::vector<EffectDesc> effects;  // the voice's own chain (Engine::set_effects)
};

// ---------- environment ----------

// What occlusion and probing ask besides the AudioOccluder boxes, the nearer hit counts: the static colliders of the world that is heard
// (its listener's, without one the world attached last), or a ray query of the caller's in their place; nullptr removes it.
using RayQueryFn = bool (*)(void* user, Vec3 origin, Vec3 direction, float max_distance, std::uint32_t mask, float& distance);
void set_ray_query(RayQueryFn fn, void* user) noexcept;

struct OccluderBox {
    float world[16]{};            // the box's local frame to world, column-major
    Vec3 center{}, size{1, 1, 1};
    std::uint32_t layers = 0xFFFFFFFFu;
};

struct ProbeRay { Vec3 direction{}; bool hit = false; float distance = 0; };
struct EnvironmentEstimate {
    float enclosure = 0;          // 0 open field, 1 sealed room
    float mean_free_path = 0;     // metres
    Vec3 opening{};               // the miss-weighted direction ambience bleeds in from; zero when sealed or fully open
    [[nodiscard]] static EnvironmentEstimate from_rays(std::span<const ProbeRay> rays, float max_distance) noexcept;
    [[nodiscard]] float decay_seconds(float max_distance) const noexcept;
    [[nodiscard]] float level_mb() const noexcept;  // -10000 dry to 0 full
};
[[nodiscard]] std::vector<Vec3> direction_fan(int count);  // golden spiral over the sphere

struct ProbeDesc {
    bool enabled = false;
    float distance = 30;
    int ray_count = 16;
    int rays_per_frame = 4;
    float smoothing = 0.8f;
    std::uint32_t layers = 0xFFFFFFFFu;
};

[[nodiscard]] dsp::ReverbParams reverb_preset(ReverbPreset p) noexcept;

// ---------- audio zones (manual 30, "Audio zones") ----------

constexpr std::uint32_t kMaxReverbSlots = 8;
constexpr std::uint32_t kVoiceSends = 3;

// A zone as the world read hands it over: its shape in world space and its behaviours with their names resolved.
struct ZoneState {
    std::uint64_t entity = 0;
    AudioShape shape = AudioShape::Box;
    float world[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // the entity's local to world, column-major
    Vec3 size{10, 4, 10};
    float radius = 5, blend = 1;
    ZoneFalloff falloff = ZoneFalloff::Smooth;
    std::int32_t priority = 0;
    std::uint32_t behaviours = 0;
    ReverbPreset reverb = ReverbPreset::Generic;
    dsp::ReverbParams reverb_params{};  // the preset's, or the User values
    schema::StringId filter_bus{};
    float lowpass_hz = 0, highpass_hz = 0, gain_db = 0;
    schema::StringId snapshot{};
    float snapshot_weight = 1;
    GroupId ambience = 0;               // 0: none, or the group did not load
    float ambience_volume = 1;
    std::array<ZoneBusVolume, kMaxZoneBusVolumes> bus_volumes{};
    std::uint32_t bus_volume_count = 0;
    schema::StringId surface_override{};
    float surface_volume_db = 0, surface_lowpass_hz = 0, surface_pitch = 1;
    std::uint32_t chain = 0;            // Reverb: an effect chain of define_chain that replaces the preset (0: none)
    bool room = false;                  // an AudioRoom on a zone with Reverb (manual 30, "Rooms and portals")
    float wall_transmission_db = -80, wall_lowpass_hz = 0, arrival_send = 1;
};
// The depth of a point inside a Collider zone's body (physics::point_depth); false when it has no convex collider or no physics.
using ZoneDepthFn = bool (*)(void* user, std::uint64_t entity, Vec3 point, float& depth);

// One zone that holds the point, in fold order (priority, then entity), with its weight and effective weights per channel.
struct ZoneWeight {
    std::uint64_t entity = 0;
    std::uint32_t zone = 0;             // index into the zones folded
    float weight = 0;
    float reverb = 0, filter = 0, snapshot = 0, ambience = 0, surfaces = 0;  // effective weights; 0 without the behaviour
    std::array<float, kMaxZoneBusVolumes> bus_volumes{};      // effective weight of each bus volume entry
};
struct ZoneFilter { schema::StringId bus{}; float lowpass_hz = 0, highpass_hz = 0, gain_db = 0; };  // 0 Hz: off
struct ZoneBusLevel { schema::StringId bus{}; float volume_db = 0; };
struct ZoneFold {
    std::vector<ZoneWeight> zones;      // capacity kept between folds
    std::vector<ZoneFilter> filters;    // per bus a zone filters
    std::vector<ZoneBusLevel> buses;    // per bus a zone's bus volumes name
    std::vector<std::uint64_t> skipped; // Collider zones without a convex collider or physics
    float base = 1;                     // the share of the reverb under all zones (the probe's)
    void clear() noexcept { zones.clear(); filters.clear(); buses.clear(); skipped.clear(); base = 1; }
};
// The weight of one zone at a point: 1 at least blend inside, 0 outside, the falloff between; false for a skipped Collider zone.
[[nodiscard]] bool zone_weight(const ZoneState& zone, Vec3 point, float& weight, ZoneDepthFn depth = nullptr, void* depth_user = nullptr) noexcept;
// The fold over the zones that hold the point; allocation-free once `out`'s vectors have grown.
void resolve_zones(std::span<const ZoneState> zones, Vec3 point, ZoneFold& out, ZoneDepthFn depth = nullptr, void* depth_user = nullptr);

// ---------- rooms and portals (manual 30, "Rooms and portals") ----------

constexpr std::uint32_t kMaxPortalDepth = 8;

// A portal as the world read hands it over: its rectangle in world space, its rooms by entity (0: found at its probe points).
struct PortalState {
    std::uint64_t entity = 0;
    float world[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // the entity's local to world, column-major
    Vec2 size{1, 2};
    float depth = 0.3f;
    std::uint64_t front_room = 0, back_room = 0;
    float open = 1, open_db = 0, closed_db = -24, closed_lowpass_hz = 1200;
    float min_distance = 1, max_distance = 25;
};
// A portal resolved for a frame: unit axes, half extents, the room node on each side (0 outside, room index + 1), its gain by `open`.
struct PortalInfo {
    std::uint64_t entity = 0;
    Vec3 centre{}, axis_x{}, axis_y{}, normal{};
    float half_x = 0.5f, half_y = 1, half_depth = 0.15f;
    std::uint32_t front = 0, back = 0;  // room nodes
    float gain = 1;                     // linear, closed_db to open_db by open
    float lowpass_hz = 0;               // 0: off
    float min_distance = 1, max_distance = 25;
    bool edge = false;                  // a way between two different nodes above -80 dB
};
// A room: the zone it is, its walls, its slot and what of it the listener hears (its share where it stands, its chain's return).
struct RoomInfo {
    std::uint64_t entity = 0;
    std::uint32_t zone = 0;             // index into the zones handed over
    float wall_transmission_db = -80, wall_lowpass_hz = 0, arrival_send = 1;
    int slot = -1;                      // its reverb slot this frame
    float listener_share = 0;           // its effective reverb weight at the listener
    float return_gain = 0;              // its best chain's gain to the listener (portals and the last portal's distance), 0 without one
    float demand = 0;                   // the own-room sends of its voices last frame, by its return: its claim on a slot
};
// A chain of portals from the listener's room (first) to a room (last), its length in metres between portal centres.
struct PortalChain {
    std::array<std::uint16_t, kMaxPortalDepth> portals{};  // indices into EnvironmentState::portals
    std::uint32_t count = 0;
    float cost = 0;
};
struct RoomChains { std::array<PortalChain, 2> chain{}; std::uint32_t count = 0; };
// What a source at a point hears through the rooms: its rooms, the chosen chain with its crossing points, length, gain and diffraction.
struct PathResult {
    std::uint32_t room = 0, second_room = 0;  // nodes: the top room at the source (0 outside) with `weight`, the next with 1 - weight
    float weight = 1;
    std::uint32_t listener_room = 0;
    bool same_room = true;              // no path: the listener's room (or both outside)
    bool through_walls = false;         // no chain within portal_depth: heard through its room's walls
    std::uint32_t portals = 0;          // the chain's portals, the listener's side first
    std::array<std::uint64_t, kMaxPortalDepth> portal_entity{};
    std::array<Vec3, kMaxPortalDepth> points{};  // crossing points, the listener's side first
    float length = 0, straight = 0;     // the path's length and the straight distance in metres
    float portal_gain = 1, portal_lowpass_hz = 0;  // the portals' product and lowest cutoff (0: off); through walls: the wall's
    float angle = 0;                    // degrees summed over the crossings
    float diffraction = 0;              // the share of 180 degrees, 0 to 1
    float clarity_loss = 0;             // through the diffraction curve
    float gain = 1;                     // rolloff at the length times portal_gain
    Vec3 pan{};                         // where the voice is panned from: the crossing nearest the listener, else the source
    float spread = 0;                   // degrees the opening subtends there
};
// The rolloff a path is judged with: a voice's; the default is a 1 to 25 m logarithmic sound.
struct PathParams {
    Rolloff rolloff = Rolloff::Logarithmic;
    float min_distance = 1, max_distance = 25;
    std::span<const CurvePoint> curve{};
    float spread = 0;
};

struct EnvironmentFrame {
    std::span<const ZoneState> zones;   // copied into the engine's kept storage
    std::span<const PortalState> portals;
    ZoneDepthFn depth = nullptr;
    void* depth_user = nullptr;
    std::uint64_t world = 0;            // the world the zones are of (detach clears them)
};
enum class SlotOwner : std::uint8_t { Free = 0, Zone = 1, Probe = 2 };
struct SlotState {
    SlotOwner owner = SlotOwner::Free;
    std::uint64_t entity = 0;           // the owning zone's
    bool releasing = false;             // its owner lost it: sends ramp to 0, free once its tail is below -80 dB
    dsp::ReverbParams params{};
    float send = 0;                     // the listener's effective weight of its reverb
    float peak = 0;                     // its output's peak meter
    std::uint32_t chain = 0;            // the chain it runs in place of the FDN (0: the FDN)
    std::vector<EffectLevel> levels;    // the chain's meters per effect
};
struct EnvironmentState {
    ZoneFold listener;                  // the fold at the listener
    std::vector<SlotState> slots;       // reverb_slots of them
    std::uint32_t sends = 0;            // the listener's sends this frame, strongest first
    std::array<std::uint8_t, kVoiceSends> send_slot{};
    std::array<float, kVoiceSends> send_weight{};
    std::uint32_t zones = 0;            // zones handed over
    std::uint64_t slots_refused = 0;    // reverbs that found no slot, since the start
    bool probe = false;                 // the probe gives a reverb
    dsp::ReverbParams probe_params{};
    std::vector<std::string> issues;    // names that resolve to nothing, skipped zones
    // rooms and portals
    std::vector<ZoneState> room_zones;  // each room's zone, in rooms order
    std::vector<RoomInfo> rooms;
    std::vector<PortalInfo> portals;
    std::vector<RoomChains> chains;     // per node (0 outside, room + 1): the two shortest chains from the listener's room
    std::uint32_t listener_room = 0;    // node
    std::uint32_t listener_second_room = 0;
    float listener_weight = 1;          // of listener_room, the second room has the rest
    bool listener_in_opening = false;   // in no room but in a portal's opening
    Vec3 listener_at{};                 // the listener's position this frame
    std::uint32_t portal_depth = 3;
    std::vector<CurvePoint> diffraction{{0, 0}, {1, 1}};  // diffraction share to loss of clarity
    std::uint64_t tree_builds = 0;      // since the start
    std::uint32_t path_updates = 0;     // this frame
    std::uint64_t path_updates_total = 0;
    std::uint32_t paths_waiting = 0;    // voices whose path waits for the next frames' budget
};
// A frame's rooms and portals resolved: the rooms of the zones, the portals' sides and gains, the listener's room; the hashes of the
// room set and of the portals' edges tell whether the portal tree must be built again.
struct RoomsHash { std::uint64_t rooms = 0, edges = 0, openings = 0; };
using EnvironmentIssueFn = void (*)(void* user, std::uint64_t entity, bool portal, std::string_view what);
// A portal's two sides as last found, kept by the caller in portal order: looked up again only when the portal or a room moved.
struct PortalSides { std::uint64_t entity = 0, key = 0; std::uint32_t front = 0, back = 0; };
RoomsHash resolve_rooms(std::span<const ZoneState> zones, std::span<const PortalState> portals, Vec3 listener, EnvironmentState& env, ZoneDepthFn depth = nullptr,
                        void* depth_user = nullptr, EnvironmentIssueFn issue = nullptr, void* issue_user = nullptr, std::vector<PortalSides>* sides = nullptr);
// The two shortest chains per room from the listener's room within portal_depth portals, the cost in metres between portal centres.
void build_portal_tree(EnvironmentState& env, std::uint32_t portal_depth);
// The fold over the rooms at a point: the top room with its weight and the next under it (nodes, 0 outside). True when no room holds the
// point but a portal's opening does: its two sides then, the nearer one first.
bool resolve_room(const EnvironmentState& env, Vec3 point, std::uint32_t& room, std::uint32_t& second, float& weight, ZoneDepthFn depth = nullptr, void* depth_user = nullptr);
// The path from a source to the listener over the environment's rooms, portals and chains; allocation-free.
void resolve_path(const EnvironmentState& env, Vec3 source, PathResult& out, const PathParams& params = {}, ZoneDepthFn depth = nullptr, void* depth_user = nullptr);
// The closest point of a portal's rectangle to the segment a to b: where it passes through, else on the rectangle's border.
[[nodiscard]] Vec3 portal_crossing(const PortalInfo& portal, Vec3 a, Vec3 b) noexcept;

// ---------- engine ----------

struct EngineDesc {
    std::string device;               // empty: native, "null": real-time without output, "offline": rendered by frame(dt)
    std::uint32_t rate = 48000;
    std::uint32_t channels = 0;       // the mixer's: 1, 2, 4, 6 or 8, folded to the endpoint's layout; 0: the endpoint's own
    std::uint32_t period_frames = 256;
    int max_voices = 32;              // the active voice cap of the pool (virtual included)
    int real_voices = 64;             // voices that hold a mixer voice; the least audible beyond it virtualise
    bool binaural = false;            // headphones: the spherical-head model on 3D voices and on a bed's speakers
    bool object_audio = false;        // 3D voices to the platform's object renderer, without one to the head model on a stereo output
    std::string object_renderer;      // empty: the platform's, "null": takes them and plays none
    float occlusion_interval = 0.15f; // seconds between occlusion rounds
    float occlusion_smooth = 8;       // clarity units per second
    int ray_budget = 64;              // occlusion rays per frame
    double schedule_lead = 0.05;      // seconds ahead synchronised starts (music stems) are scheduled
    std::uint32_t reverb_slots = 4;   // reverbs that run at once (zones and the probe), 1 to kMaxReverbSlots
    std::uint32_t surface_events_per_frame = 8;  // surface events that start in a frame, the strongest first
    std::uint32_t sliding_pairs = 8;  // sliding contacts that loop their slide sound at once, the fastest first
    std::uint32_t contact_log = 1024; // the physics contact log's records, which impacts read (manual 35)
    bool convolution = true;          // convolution effects run; off: their FDN fallback (settings.audio.convolution, a tier's audio.convolution)
    std::uint32_t portal_depth = 3;   // portals a path crosses at most, 1 to kMaxPortalDepth
    std::uint32_t path_updates_per_frame = 8;  // paths of moved voices updated a frame, the oldest first
    float move_threshold = 0.25f;     // metres a voice or the listener moves before its room or path is looked at again
    ClipPolicy clips{};
    std::string capture;              // a WAV file the master output is written to
};

struct BusMeter { float peak = 0, rms = 0; };
struct BusState {
    std::string id, parent;
    float volume = 1, user_volume = 1, duck_gain = 1, snapshot_db = 0, effective = 1;  // effective: the whole chain
    float zone_db = 0, zone_lowpass_hz = 0, zone_highpass_hz = 0;  // the listener's audio zones on this bus; 0 Hz: off
    std::vector<EffectLevel> effects;  // its chain's meters per effect
    bool mute = false, solo = false;
    BusMeter meter{};
    int voices = 0;
    bool bypass_window = false;
};

struct Stats {
    std::string backend, device;
    std::uint32_t rate = 0, channels = 0, period_frames = 0, buffer_frames = 0;  // the device's
    std::uint32_t mix_channels = 0;   // the mixer's, folded where the device has others
    std::string object_renderer;      // empty: none runs
    int objects = 0, bed_parts = 0;   // voices at the object renderer, mixer voices that play a bed's channels
    bool head_tracked = false;
    std::uint32_t frames_per_burst = 0;
    double measured_output_latency = -1;
    double output_latency = 0;        // seconds, the device's buffer plus its own
    double cpu = 0;                   // the mixer's share of the audio thread's time, 0..1
    std::int64_t mix_ns = 0;          // the last callback's mixing time
    std::int64_t mix_total_ns = 0;    // every callback's mixing time since the start
    std::uint64_t callbacks = 0, frames = 0, underruns = 0, stream_underruns = 0, dropped_commands = 0;  // underruns: the device's plus the streams'
    bool device_alive = true;         // false while the output endpoint is gone and the backend waits for another
    int voices = 0, real = 0, virtualized = 0, music = 0, streams = 0;
    int silent = 0;                   // of the virtual voices, those parked for gain 0 (manual 30, "Sound groups and voices")
    std::uint64_t slots_refused = 0;  // reverbs that found no slot
    std::uint64_t surface_raised = 0, surface_events = 0, surface_played = 0, surface_budget_dropped = 0, contacts_missed = 0;  // since the start (manual 30, "Surface table and events")
    std::uint64_t tree_builds = 0, path_updates = 0;  // since the start (manual 30, "Rooms and portals")
    double time = 0;
};

class Music;
class VoiceOver;  // voice_over.hpp

// What holds the game's audio from the host's side (Engine::hold): the splash or loading screen covering the game, a suspension, a window without focus.
enum class HoldReason : std::uint8_t { Splash = 1, Suspended = 2, Focus = 4 };

class Engine {
public:
    Engine();
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    [[nodiscard]] bool start(const EngineDesc& desc, std::string& error);
    // On the opening thread when the open ended, unless a stop came first: the device's facts, or null and the reason.
    using OpenedFn = std::function<void(const DeviceInfo* opened, const std::string& error)>;
    // Returns at once; the device opens on a thread of its own (manual 30, "Opened beside").
    void start_beside(const EngineDesc& desc, OpenedFn opened = {});
    // A beside open has not been taken yet; take_opened takes one that ended, as every director frame does.
    [[nodiscard]] bool opening() const noexcept;
    void take_opened();
    void stop() noexcept;
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] const EngineDesc& desc() const noexcept JAGE_LIFETIMEBOUND;
    // Drops voices, music, groups, buses, snapshots and user volumes; the device keeps running.
    void reset();

    // The director's frame on the game thread (unscaled seconds); an offline device renders the same span here.
    void frame(double dt);
    [[nodiscard]] double time() const noexcept;
    [[nodiscard]] std::uint64_t mixer_frames() const noexcept;  // frames the mixer has rendered

    // buses
    BusId define_bus(const BusDesc& desc);   // a bus with the same id is replaced in place
    [[nodiscard]] BusId find_bus(std::string_view id) const noexcept;  // kMasterBus for "master" and empty, else 0xFFFFFFFF when unknown
    void set_bus_volume(BusId bus, float volume);
    void set_bus_mute(BusId bus, bool mute);
    void set_bus_solo(BusId bus, bool solo);
    [[nodiscard]] std::vector<BusState> buses() const;
    void set_user_volume(std::string_view bus_id, float volume);
    [[nodiscard]] float user_volume(std::string_view bus_id) const noexcept;
    void reset_user_volumes();
    void set_speaker_channels(std::uint32_t count) noexcept;
    std::uint64_t user_volume_serial() const noexcept;  // changes with every user volume change (SfAudioSettings.Changed)
    [[nodiscard]] float chain_authored(BusId bus) const noexcept;
    [[nodiscard]] float chain_user(BusId bus) const noexcept;
    [[nodiscard]] float duck_gain(BusId bus) const noexcept;  // the deepest duck along the chain

    [[nodiscard]] bool set_loudness_window(LoudnessWindow settings) noexcept;
    [[nodiscard]] LoudnessState loudness_window() const noexcept;

    void define_snapshot(const Snapshot& s);
    [[nodiscard]] bool transition_to(std::string_view snapshot, float seconds);  // "" leaves every snapshot
    [[nodiscard]] bool transition_weighted(std::span<const std::string> snapshots, std::span<const float> weights, float seconds);
    [[nodiscard]] std::string active_snapshot() const;
    [[nodiscard]] std::vector<std::string> snapshots() const;

    // a mixer document (buses, ducking, snapshots) as `jage` writes and the Unity converter produces it
    [[nodiscard]] bool load_mixer(const core::json::Value& doc, std::string& error);
    [[nodiscard]] core::json::Value mixer_json() const;

    // parameters: the same name redefines the range and default in place, the value clamped into it; kNoParameter past 64
    ParamId define_parameter(const ParameterDesc& desc);
    [[nodiscard]] ParamId find_parameter(std::string_view name) const noexcept;
    // the target, clamped to the range, reached `seconds` from now on the mixer's clock (0: at the end of the next block); false when unknown
    bool set_parameter(ParamId id, float value, double seconds = 0);
    bool set_parameter(std::string_view name, float value, double seconds = 0);
    [[nodiscard]] float parameter(ParamId id) const noexcept;  // the last target, the default before any set; 0 when unknown
    [[nodiscard]] std::vector<ParameterState> parameters() const;
    [[nodiscard]] ParameterState parameter_state(ParamId id) const;  // one of parameters(); a default state when unknown
    // While on, the mixer records every block's parameter values and its master RMS; take drains them (tests, `jage audio weather`).
    struct ParameterBlock {
        std::uint64_t frame = 0;       // the block's first mixer frame
        std::uint32_t frames = 0;
        float rms = 0;                 // the master output's RMS over the block, every channel
        std::array<float, kMaxParameters> values{};  // by ParamId, at the block's end
    };
    void trace_parameters(bool on);
    [[nodiscard]] std::vector<ParameterBlock> take_parameter_trace();

    // sound groups
    GroupId define_group(const SoundGroupDesc& desc);  // same id: replaced in place
    [[nodiscard]] GroupId find_group(std::string_view id) const noexcept;
    [[nodiscard]] const SoundGroupDesc* group(GroupId id) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::vector<std::string> group_ids() const;

    // playback; an invalid handle is a refused play (unknown group, no variation, retrigger, inaudible one-shot, full limit without stealing)
    VoiceHandle play(GroupId group, const PlayOptions& options = {});
    VoiceHandle play(const ClipRef& clip, const PlaybackParams& params, const PlayOptions& options = {});
    [[nodiscard]] VoiceHandle play_stream(AudioGenerator fill, std::uint32_t channels = 2, std::string_view bus = {});
    [[nodiscard]] std::uint64_t stream_underruns(VoiceHandle voice) const noexcept;
    void stop(VoiceHandle v);
    void stop_all();
    // Stops every voice of the group as stop() does; the number stopped. Group 0 (a voice played from a clip) stops nothing.
    int stop_group(GroupId group);
    void set_position(VoiceHandle v, Vec3 position, Vec3 velocity = {});
    void set_volume_scale(VoiceHandle v, float scale);
    void set_pitch_scale(VoiceHandle v, float scale);
    void set_lowpass(VoiceHandle v, float hz);  // PlayOptions::lowpass_hz of a playing voice; 0: off
    void set_params(VoiceHandle v, const PlaybackParams& params);  // an AudioSource changed its fields while playing
    // The voice's own chain (manual 30, "Effects on one source"); false: unknown voice, more than 8 effects or a convolution.
    bool set_effects(VoiceHandle v, const std::vector<EffectDesc>& effects);
    void seek(VoiceHandle v, double seconds);
    // A held voice (PlayOptions::hold) starts where it now is; false when it ended (a 3D one-shot beyond 1.15 times its max distance).
    bool start_held(VoiceHandle v);
    [[nodiscard]] bool active(VoiceHandle v) const noexcept;
    // The clip's seconds at the speaker, every loop counted on; a voice at gain 0, which holds no mixer voice, counts the same.
    [[nodiscard]] double audible_seconds(VoiceHandle voice) const noexcept;
    // The monotonic time the last frame mixed of a voice is heard; 0 when the device cannot tell.
    [[nodiscard]] std::int64_t audible_until_ns(VoiceHandle voice) const noexcept;
    [[nodiscard]] VoiceState voice(VoiceHandle v) const noexcept;
    [[nodiscard]] std::size_t pool_size() const noexcept;
    [[nodiscard]] int active_voices(GroupId group) const noexcept;  // group 0 (clip voices) counts nothing
    void set_roll_source(std::function<float()> roll);  // the variation, pitch and volume rolls from a test's function; empty: the group's stream
    void set_max_voices(int n);
    void set_real_voices(int n);

    // listener, pause, output
    void set_listener(const Listener& l, bool present = true);
    [[nodiscard]] const Listener& listener() const noexcept JAGE_LIFETIMEBOUND;  // as set, without the head pose

    // Head tracking (manual 30, "Head tracking"): the head's pose in the listener's frame, set as often as the source has a new one; 3D
    // voices and beds are heard from it, a voice's own doppler and distance too.
    void set_head_pose(const HeadPose& pose);
    void clear_head_pose();
    [[nodiscard]] bool head_tracked() const noexcept;
    [[nodiscard]] const HeadPose& head_pose() const noexcept JAGE_LIFETIMEBOUND;
    void set_listener_volume(float volume);  // global setting (AudioSettings.ListenerVolume), multiplied by listener().volume
    [[nodiscard]] float listener_volume() const noexcept;
    void set_paused(bool paused);  // the game's own pause (AudioListener.pause)
    [[nodiscard]] bool paused() const noexcept;
    // A host's hold over the game's audio, kept apart from the game's pause: the mix stops while any reason holds or the game paused it.
    void hold(HoldReason reason, bool held);
    [[nodiscard]] bool held(HoldReason reason) const noexcept;
    [[nodiscard]] bool silenced() const noexcept;  // paused or held
    void set_binaural(bool on);

    // occlusion geometry, probing and audio zones (the ECS systems set them every frame)
    void set_occluders(std::span<const OccluderBox> boxes);  // copied into the engine's kept storage
    [[nodiscard]] bool ray(Vec3 origin, Vec3 direction, float max_distance, std::uint32_t mask, float& distance) const;
    void set_probe(const ProbeDesc& probe);
    [[nodiscard]] const EnvironmentEstimate& estimate() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::uint64_t estimates() const noexcept;  // completed fans
    // the audio zones of the attached world (the ECS read sets them every frame); the fold runs in the next frame()
    void set_environment(const EnvironmentFrame& frame);
    [[nodiscard]] const EnvironmentState& environment() const noexcept JAGE_LIFETIMEBOUND;
    // the fold over the kept zones at any point (audio.zone.resolve, tests)
    void zones_at(Vec3 point, ZoneFold& out) const;
    [[nodiscard]] std::span<const ZoneState> zones() const noexcept JAGE_LIFETIMEBOUND;  // as set_environment kept them, names resolved
    // the path of a source at any point to the listener (audio.room.resolve, tests)
    void path_to(Vec3 source, PathResult& out, const PathParams& params = {}) const;
    // the diffraction curve: share of 180 degrees to loss of clarity, points by share; empty: linear
    void set_diffraction(std::span<const CurvePoint> curve);

    // effect chains (manual 30, "Effect chains"): a zone's by its ChainId, a bus's in its BusDesc
    using ChainId = std::uint32_t;
    ChainId define_chain(const EffectChainDesc& chain);  // the same id is replaced in place; slots running it swap at their next frame
    [[nodiscard]] ChainId find_chain(std::string_view id) const noexcept;  // 0 when unknown
    [[nodiscard]] const EffectChainDesc* chain(ChainId id) const noexcept JAGE_LIFETIMEBOUND;
    // a live parameter of a bus's effect (`mix` and `bypass` included) reached `seconds` from now; false when unknown
    bool set_effect(BusId bus, std::string_view effect, std::string_view param, float value, double seconds = 0);
    [[nodiscard]] float effect(BusId bus, std::string_view effect, std::string_view param) const noexcept;  // where it stands, the snapshots' values with it; NaN when unknown
    void set_convolution(bool on);   // off: every convolution runs its FDN fallback (a quality tier)
    void set_reverb_slots(std::uint32_t slots);  // the slots in use, 1 to the mixer's reverb_slots (a quality tier's audio.reverb_slots)
    [[nodiscard]] bool convolution() const noexcept;
    [[nodiscard]] std::uint64_t chain_swaps() const noexcept;  // structural swaps the mixer made since the start
    // the return bus of the reverb slots (the mixer document's environment.return_bus); empty: master
    void set_return_bus(std::string_view bus);
    [[nodiscard]] std::string return_bus() const;

    // music
    [[nodiscard]] Music& music() noexcept JAGE_LIFETIMEBOUND;
    TrackId define_track(const MusicTrackDesc& desc);
    [[nodiscard]] TrackId find_track(std::string_view id) const noexcept;
    [[nodiscard]] const MusicTrackDesc* track(TrackId id) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] VoiceOver& voice_over() noexcept JAGE_LIFETIMEBOUND;  // spoken lines (voice_over.hpp)

    // capture of the master output into a WAV file; ends at stop_capture or stop()
    [[nodiscard]] bool start_capture(std::string_view path, std::string& error);
    void stop_capture();
    [[nodiscard]] bool capturing() const noexcept;
    // A second reader of the master output beside the WAV (a recording's sound): `sink` gets interleaved samples at `rate` x `channels`
    // on the thread that runs update and stop, from now until stop_tap or stop(); one tap at a time.
    using TapSink = std::function<void(std::span<const float> interleaved)>;
    [[nodiscard]] bool start_tap(TapSink sink, std::uint32_t& rate, std::uint32_t& channels, std::string& error);
    void stop_tap();

    [[nodiscard]] Stats stats() const;
    [[nodiscard]] DeviceInfo device_info() const;
    [[nodiscard]] std::uint32_t mix_channels() const noexcept;  // the mixer's layout, 0 while it does not run
    // The running object renderer, an empty name without one, and its places as the mixer's last block had them.
    [[nodiscard]] ObjectInfo object_renderer() const;
    struct ObjectState { std::uint32_t object = 0; VoiceHandle voice{}; Vec3 position{}; float peak = 0; };  // position: the listener's frame, metres
    [[nodiscard]] std::vector<ObjectState> objects() const;
    // Latency of a play command to the speaker as the mixer saw it: monotonic ns from play() to the output time of its first frame.
    [[nodiscard]] std::int64_t last_start_latency_ns() const noexcept;

    struct Impl;
    [[nodiscard]] Impl& impl() noexcept JAGE_LIFETIMEBOUND { return *impl_; }

private:
    std::unique_ptr<Impl> impl_;
};

// The process's engine (one output, one listener); its device opens on start().
[[nodiscard]] Engine& engine() noexcept;
[[nodiscard]] VoiceHandle source_voice(ecs::World& world, std::uint64_t entity);
// Starts engine() unless it runs: the device from JAGE_AUDIO_DEVICE, "null" under CI or without a display, else the native one.
// A run without audio (set_run_without_audio) starts none: the script ABI's calls then do nothing.
bool ensure_started(std::string& error);
// The same with the device opened on a thread of its own (Engine::start_beside); one that did not open for an earlier start is tried again.
bool ensure_started_beside(std::string& error);
// A host whose run has no audio (--audio-device none, a server) says so, and clears it when the run ends.
void set_run_without_audio(bool without, std::string_view reason = {});
[[nodiscard]] bool run_without_audio();
// The project clips load from when a caller names none (Resources.Load, the script ABI); the host sets it at a run's start and end.
// It is the run boundary of the script clips: every clip handle is dropped, and handles and runtime clip ids count from 1 again.
void set_project_folder(std::string_view folder);
// The same with the project's resolved root, shared with its Project (manual 30); null clears it.
void set_project_root(std::shared_ptr<const platform::ResolvedRoot> root);
[[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> project_root();
[[nodiscard]] std::vector<std::string> project_bus_names(std::string_view project);
// An impulse response asset of a project made ready to play: decoded, derived (JAGEIR01) and transformed at the engine's rate; a
// built game reads its derived blob through the impulse response table. On the calling thread; the engine's chains load on the clip worker.
[[nodiscard]] std::shared_ptr<const ImpulseResponse> load_impulse_response(std::string_view project, std::uint64_t asset, std::string_view path, std::uint32_t rate);
// A response's facts as JSON (`jage audio ir info`, audio.ir.info): length, channels, lead and latency, decay per band, memory, partitions.
[[nodiscard]] core::json::Value impulse_response_value(const ImpulseResponse& ir);
// Defines every mixer, sound group and music track document of a project; returns how many loaded, the rest in `issues`.
std::size_t load_project_audio(std::string_view project, std::vector<std::string>& issues);
// Its two halves: the files with their clips, on any thread, and their definition in engine(), on the director's.
struct ProjectAudio {
    std::string project;
    std::vector<EffectChainDesc> chains;
    std::vector<core::json::Value> mixers;
    std::vector<SoundGroupDesc> groups;
    std::vector<MusicTrackDesc> tracks;
    std::optional<core::json::Value> surfaces;  // the surface table's document
    std::vector<std::pair<std::uint64_t, SoundGroupDesc>> surface_groups;  // those its stops name by file or asset id
    std::vector<std::string> issues;
};
[[nodiscard]] ProjectAudio read_project_audio(std::string_view project, const ClipPolicy& policy);
std::size_t define_project_audio(const ProjectAudio& read, std::vector<std::string>& issues);
void hold_project_audio_reads(bool on) noexcept;  // tests: read_project_audio waits while it is on
// The project's documents below assets/ whose names end in `suffix` (".mixer.json"), each checked below the project.
[[nodiscard]] std::vector<std::string> project_audio_documents(std::string_view project, std::string_view suffix);
// The engine's stats, buses and groups as JSON: `jage audio stats`, the audio.stats command and the script ABI.
[[nodiscard]] core::json::Value stats_json();
// Every parameter as JSON (name, min, max, default, value, mixer, weather): `jage audio parameters`, audio.parameters, the script ABI.
[[nodiscard]] core::json::Value parameters_json();
// A quality tier's audio keys (audio.convolution, audio.reverb_slots) applied to engine(), the project's defaults where it sets none.
void apply_quality_tier(const core::json::Value& project_settings, std::string_view tier);
// The project's settings.audio as an EngineDesc (rate, period, voice budgets).
[[nodiscard]] EngineDesc project_engine_desc(std::string_view project);
// The same for the project this process runs: what its loader took (scene::load_project), the profile's settings over the project's.
[[nodiscard]] EngineDesc run_engine_desc(std::string_view project);

class Music {
public:
    explicit Music(Engine::Impl& e);
    ~Music();
    Music(const Music&) = delete;
    Music& operator=(const Music&) = delete;
    static float crossfade_weight(float progress) noexcept;  // equal power: sin(progress * pi / 2)
    void play(TrackId track, float crossfade);      // the current track again is a no-op; 0 stops with a fade
    void stop(float fade) { play(0, fade); }
    void stop_immediate();
    // The track changes on a beat, a bar, a marker or the loop's end, to the sample; 0: silence from there. A later transition or play takes
    // its place; false for an unknown track. The current track ends a waiting transition and goes on.
    bool transition(TrackId track, const MusicTransition& how = {});
    void cancel_transition();                        // one that has not begun
    bool stinger(const MusicStinger& what);          // a clip once over the music; false without a clip or an output
    [[nodiscard]] MusicState state() const noexcept;
    // Beats, markers and tracks about two schedule leads before they sound: to `handler` on the thread of Engine::frame, and into the queue
    // take_events empties while queue_events is on (it keeps the last 256).
    void on_event(std::function<void(const MusicEvent&)> handler);
    void queue_events(bool on);
    [[nodiscard]] std::vector<MusicEvent> take_events();
    void lift(double quiet = 0);                     // the output goes: the stems start again on the next one at their playheads, `quiet` seconds without a block further on
    void reset();                                    // stops at once and counts the play_playlist calls from the first again
    void set_stem_audible(std::string_view stem, bool audible, float fade);
    [[nodiscard]] float stem_gain(std::string_view stem) const noexcept;
    [[nodiscard]] float stem_fade(std::string_view stem) const noexcept;
    [[nodiscard]] bool stem_playing(std::string_view stem) const noexcept;  // its mixer voice runs, audible or not
    [[nodiscard]] double stem_time(std::string_view stem) const noexcept;   // seconds into the stem's clip
    [[nodiscard]] bool stem_looping(std::string_view stem) const noexcept;
    [[nodiscard]] TrackId current() const noexcept;
    [[nodiscard]] bool fading() const noexcept;
    [[nodiscard]] std::size_t active_stems() const noexcept;   // stems of every live track, fading ones included
    [[nodiscard]] std::size_t current_stems() const noexcept;
    void play_playlist(const PlaylistDesc& playlist);
    void next();
    [[nodiscard]] bool playlist_active() const noexcept;
    void update(double dt);
    struct State;

private:
    Engine::Impl& e_;
    std::unique_ptr<State> s_;
};

// Plays a 440 Hz tone for two seconds, pumps native lifecycle events and logs output timing through diagnostics.
[[nodiscard]] bool output_probe(std::string_view backend);

// The environment as JSON, one shape for `jage audio environment`, audio.environment, audio.zone.resolve and the script ABI (manual 30).
[[nodiscard]] core::json::Value environment_value(const Engine& e);
[[nodiscard]] core::json::Value music_value(Engine& e);  // the track, its bar and beat, a waiting transition and the stems
[[nodiscard]] core::json::Value fold_value(const ZoneFold& fold, std::span<const ZoneState> zones);
[[nodiscard]] core::json::Value path_value(const EnvironmentState& env, const PathResult& path);
[[nodiscard]] core::json::Value rooms_value(const EnvironmentState& env);  // the rooms, portals and the listener's portal tree

// The ECS side (manual chapter 30, "Components"): a host attaches its worlds; host_frame reads them, nothing is written back.
void attach_world(ecs::World& world, std::string_view project = {});  // its audio components play through engine(); clips load from the project
void attach_world(ecs::World& world, std::shared_ptr<const platform::ResolvedRoot> project);  // the same, holding the project's resolved root
void prewarm_world(ecs::World& world);  // prewarm_document for an attached world, from its AudioSource and AudioZone columns
void detach_world(ecs::World& world);
// Detaches any attached world matching `world_id` (safe if already destroyed) and fades its active voices out over kStopFade frames.
void detach_world_id(std::uint64_t world_id);
// Switches the attached world from `from_world_id` to `to`, fading out the old world's voices and fading in `to`'s initial voices over kStopFade frames.
void switch_world(std::uint64_t from_world_id, ecs::World& to, std::string_view project = {});
struct ListenerPose {
    const ecs::World* world = nullptr;
    Vec3 position{};
    Quat rotation{};
    bool cut = false;
};
// The host's frame: the director's tick with the frame's seconds (the fixed step under --fixed-hz), before the scripts' frame end.
void host_frame(double dt, const ListenerPose* pose = nullptr);
// A host's listener that outranks every attached world's AudioListener (the editor's audition); null gives the worlds theirs back.
void set_listener_override(const Listener* listener);
// The fold at `point` over a world's enabled AudioZones as host_frame hands them to engine(), names checked against its mixer without
// a warning, sound groups loaded from `project`; the world need not be attached. The caller brings LocalToWorld and physics up to date.
void fold_world_zones(ecs::World& world, std::string_view project, Vec3 point, ZoneFold& out, std::vector<ZoneState>& zones);
// The path from `source` to a listener at `listener` over a world's rooms and portals, as fold_world_zones reads them; `env` holds the
// rooms, portals and the tree it was judged over.
void world_path(ecs::World& world, std::string_view project, Vec3 listener, Vec3 source, PathResult& out, EnvironmentState& env, std::vector<ZoneState>& zones);
[[nodiscard]] bool attached(const ecs::World& world) noexcept;
// The listener an attached world hears from: its enabled AudioListener of the highest priority; false when it has none.
[[nodiscard]] bool world_listener(ecs::World& world, Vec3& position);
// The attached world whose listener the engine hears (host_frame's last world with an enabled AudioListener); null when none.
[[nodiscard]] const ecs::World* listener_world();
// The attached worlds' AudioSource states: seen, started, never_started and the first eight never started by name (`jage play --json`, audio.stats).
[[nodiscard]] core::json::Value source_report();

// ---------- the weather at the listener (manual chapter 30, "Weather parameters") ----------

// The weather's values at a point, a pure function of step and position; `weather` false: no Weather, `sea` false: no Ocean.
struct WeatherValues {
    bool weather = false, sea = false;
    float rain = 0, wind = 0, gust = 0, fog = 0;
    float wave_height = 0, surface = 0, breaking = 0;
};
[[nodiscard]] WeatherValues weather_values(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position);
// Sets the weather's parameters the values hold (weather.* with `weather`, sea.* with `sea`), each reached `seconds` from now.
void apply_weather_values(Engine& engine, const WeatherValues& values, double seconds);
// The gust a frame of `seconds` sets: `gust` at most kGustRate x seconds from the director's weather.gust.
[[nodiscard]] float limit_gust(const Engine& engine, float gust, double seconds);
// The rain likewise: at most kRainRate x seconds from the director's weather.rain.
[[nodiscard]] float limit_rain(const Engine& engine, float rain, double seconds);
// The system `audio.weather` does this once a frame in listener_world() only, the gust and the rain limited, after water::prefetch_sea_point.

// The measurement and the tests' path: a Clear to Storm style transition rendered offline with the system in a simulation.
struct WeatherRunDesc {
    std::uint32_t from = 0, to = 3;    // weather::WeatherPreset values (Clear, Storm)
    double seconds = 60;               // the transition's length; the run renders one more second on each side
    std::uint32_t hz = 60;             // the simulation's rate, one frame a step
    Vec3 listener{0, 3, 0};
    bool zone = false;                 // a 14 m/s Custom zone with a transition of its own whose blend holds the listener
    bool rain_layer = true;            // a looping 375 Hz tone of amplitude 0.5 whose sound group's volume curve follows weather.rain
    std::string capture;               // a WAV of the master output
    std::uint32_t workers = 0;         // the job system as started when 0, else restarted with this many
    float gustiness = -1;              // 0 to 1: a Custom weather of 12 m/s at this gustiness for the run (from and to unused)
    std::uint32_t seed = 1;            // the Weather's seed, the gusts'
    double drive = 0;                  // m/s the listener drives against the wind from its place, so fronts meet it faster
    double pace = 0;                   // > 0: frames no faster than this many times real time, as a game's jobs see them; 0: as fast as they render
};
struct WeatherRunTrack {
    std::string name;
    float min = 0, max = 1;            // the parameter's range
    float first = 0, last = 0, lowest = 0, highest = 0;
    float max_step = 0;                // the largest change between two consecutive mixer blocks
    double max_step_at = 0;            // seconds into the run
    std::uint64_t max_step_frames = 0; // the length of that block
};
struct WeatherRunReport {
    std::uint64_t hash = 0;            // over every block's weather parameter values and every frame's targets
    std::uint32_t frames = 0, blocks = 0, workers = 0;
    std::vector<WeatherRunTrack> tracks;
    double source_us_median = 0, source_us_max = 0;  // the weather source a frame: values and sets
    std::uint32_t slow_frames = 0;     // frames whose source took over 2 ms (a stair's sea built)
    double source_cpu_us_max = 0;      // the source's thread CPU time in its costliest frame after the first
    double source_us_first = 0, source_us_max_after = 0;  // the source's wall time in the first frame and in the slowest after it
    double wall_seconds = 0;           // the run's wall time
    std::uint64_t sampler_stalls = 0;  // after the first frame: samplers the source built or waited for (water::sampler_stalls)
    std::uint64_t sampler_builds = 0;  // every sampler built during the run, prefetched or not
    float gust_raw_rate = 0;           // from 2 s on: the largest change a second of the gust at the listener between two frames
    std::uint32_t gust_limited = 0;    // from 2 s on: frames whose gust at the listener moved more than kGustRate allows
    float gust_max_deviation = 0, gust_rms_deviation = 0;  // from 2 s on: weather.gust's target against the gust at the listener
    float rms_first = 0, rms_last = 0;             // the rain layer's master RMS, the first and last block
    float rms_worst_drop = 0;          // the largest fall of a block's RMS below its predecessor's, relative
    std::uint32_t dropouts = 0;        // blocks more than 1 percent below their predecessor
    std::vector<Engine::ParameterBlock> blocks_trace;  // every block (frame, length, RMS, values)
    std::vector<WeatherValues> frame_values;           // the values the system set each frame
    std::vector<std::uint64_t> frame_steps;
};
[[nodiscard]] WeatherRunReport run_weather_audio(const WeatherRunDesc& desc);

}  // namespace jage::audio
