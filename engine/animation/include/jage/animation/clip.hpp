#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/skeleton.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Clips (manual chapter 32, "Clips"): curves of glTF, FBX and clip documents resampled, reduced by an error target and quantised.
namespace jage::animation {

// A curve key; tangents are slopes per second (Hermite), `step` holds the value until the next key.
struct CurveKey { float time = 0, value = 0, in_slope = 0, out_slope = 0; bool step = false; };
struct Curve {
    std::vector<CurveKey> keys;
    [[nodiscard]] float evaluate(float time) const noexcept;
};

// A typed event on the timeline: a name with one value of each kind, fired when the playhead crosses it.
struct ClipEvent { float time = 0; std::string name; float float_value = 0; std::int32_t int_value = 0; std::string string_value; };
struct ClipMarker { float time = 0; std::string name; };

// What changes a clip's sampling: looping, the cycle offset and what the root motion keeps.
struct ClipSettings {
    bool loop = false;            // loopTime
    bool loop_pose = false;       // loopBlend: the last frame blends into the first
    float cycle_offset = 0;       // normalised
    bool bake_rotation = false;   // root rotation stays in the pose (keepOriginalOrientation off: baked)
    bool bake_height = false;     // root y stays in the pose
    bool bake_xz = false;         // root xz stays in the pose
    float speed = 1;
};

// The source form of a clip: per bone (by name) translation, rotation (quaternion components) and scale curves, property
// curves over component fields ("Component.field.x"), events and markers.
struct BoneCurves {
    std::string bone;
    Curve t[3], r[4], s[3];
    bool has_t = false, has_r = false, has_s = false;
    bool aside = false;  // the translation holds no way: other bones come first as the root of the motion table
    bool euler = false;  // r[0..2] hold Euler degrees turned about z, then x, then y, r[3] unused
    float error = 0;     // what the reduction may move this bone by, in radians and metres; 0: the clip's targets
};
struct PropertyCurve { std::string path; Curve curve; };
// A warp window (manual chapter 32, "Motion warping"): the take's import setting and the .clip.json key `warp` share it.
using WarpWindow = assets::WarpWindow;
enum class SampleRateSource : std::uint8_t { Document, Source, Model, Take, FrameLimit };
[[nodiscard]] const char* sample_rate_source_name(SampleRateSource source) noexcept;
struct TakeSampling {
    float start = 0, duration = 0, rate = 30;
    SampleRateSource source = SampleRateSource::Source;
};
[[nodiscard]] TakeSampling take_sampling(const assets::ClipData& take);
struct ClipSource {
    std::string name;
    float duration = 0;
    float sample_rate = 30;
    std::vector<BoneCurves> bones;
    std::vector<PropertyCurve> properties;
    std::vector<ClipEvent> events;
    std::vector<ClipMarker> markers;
    std::vector<WarpWindow> warp;
    ClipSettings settings;
    std::string root_bone;  // the bone whose motion the motion table records ("" : the first bone of the skeleton it binds to that is not aside)
    SampleRateSource sample_rate_source = SampleRateSource::Document;
    float time_precision = 0;  // seconds lost to rounding absolute key times
};
[[nodiscard]] bool clip_from_model(const assets::Model& model, std::size_t clip, ClipSource& out, std::string& error);
// `.clip.json` documents (format "jage-clip"): a clip as plain keys, what a converter or a tool writes.
[[nodiscard]] bool clip_from_json(const core::json::Value& v, ClipSource& out, std::string& error);
[[nodiscard]] core::json::Value clip_to_json(const ClipSource& c);

// Error targets of the reduction: model-space distance the joints below a bone and its shell may move, translations and scales directly.
struct Compression {
    float position_error = 0.0005f;  // metres at every joint below and on the shell
    float shell = 0.05f;             // metres around every bone, so that a turn about any axis counts
    float translation_error = 0.0001f;
    float scale_error = 0.0001f;
    float property_error = 0.0001f;
};

// A compressed track: keys at whole frames, linear between them; rotations in 48 bits (smallest three), translations and
// scales in 16 bits per component over the track's range. A track with one key is constant.
struct Track {
    std::uint16_t bone = 0;
    std::uint8_t kind = 0;  // 0 translation, 1 rotation, 2 scale
    std::vector<std::uint16_t> frames;
    std::vector<std::uint16_t> values;  // three per key
    float lo[3] = {0, 0, 0}, extent[3] = {0, 0, 0};
};
struct PropertyTrack { std::string path; std::vector<std::uint16_t> frames; std::vector<float> values; };
// The motion of the root bone per frame (its model-space position and yaw), the import-baked motion table.
struct MotionFrame { Vec3 position{}; Quat yaw{}; };

struct Clip {
    std::string name;
    float duration = 0;
    float sample_rate = 30;
    std::uint32_t frames = 1;            // samples from 0 to duration
    std::vector<std::string> bones;      // track targets by name
    std::vector<Track> tracks;
    std::vector<PropertyTrack> properties;
    std::vector<ClipEvent> events;
    std::vector<ClipMarker> markers;
    std::vector<WarpWindow> warp;
    ClipSettings settings;
    std::string root_bone;
    std::vector<MotionFrame> motion;     // one per frame
    std::uint32_t source_keys = 0;       // keys before the reduction
    SampleRateSource sample_rate_source = SampleRateSource::Document;
    [[nodiscard]] std::uint32_t kept_keys() const noexcept;
    [[nodiscard]] std::size_t bytes() const noexcept;  // the compressed tracks
};

// Resamples, reduces and quantises; `skeleton` gives the error targets and the root bone (a clip without one uses defaults).
[[nodiscard]] Clip compress(const ClipSource& source, const Compression& settings = {}, const Skeleton* skeleton = nullptr);
[[nodiscard]] std::vector<std::uint8_t> serialize_clip(const Clip& c);
[[nodiscard]] bool deserialize_clip(std::span<const std::uint8_t> bytes, Clip& out);
constexpr std::uint32_t kClipEncoderVersion = 11;

// How a clip's tracks land on a skeleton: per clip bone the skeleton bone (-1: none).
struct ClipBinding { std::vector<int> bones; std::uint64_t skeleton = 0; };
[[nodiscard]] ClipBinding bind_clip(const Clip& clip, const Skeleton& skeleton);
// The editor preview's clip time, play's clip_phase in float: normalised state time plus the cycle offsets, in clip seconds.
[[nodiscard]] inline float state_sample_time(const Clip& clip, float normalized, float offsets) noexcept { return (normalized + offsets + clip.settings.cycle_offset) * clip.duration; }
// The clip time a time samples at: wrapped for a looping clip, clamped to the clip for another.
[[nodiscard]] float clip_time(const Clip& clip, float time) noexcept;
// Which parts of its root's movement a take hands to the figure; the others stay in the pose. Nothing else reads the bake settings.
struct FigureShare { bool ground = true, height = true, turn = true; };
[[nodiscard]] FigureShare figure_share(const Clip& clip) noexcept;
// A frame of the motion table as the figure moves by it: a part that stays in the pose stands still at the take's start.
[[nodiscard]] MotionFrame figure_frame(const Clip& clip, std::size_t frame) noexcept;
// Takes the figure's movement up to `time` out of a sampled pose, so that both together stand where the take's root stands.
void strip_root(const Clip& clip, const ClipBinding& binding, float time, Pose& pose);
// Writes the clip's bones at `time` into `pose` (other bones keep their value). Time wraps for looping clips.
void sample(const Clip& clip, const ClipBinding& binding, float time, Pose& pose);
// The same without the wrap: a looping clip's end is its last frame, not its first.
void sample_to_end(const Clip& clip, const ClipBinding& binding, float time, Pose& pose);
// A property curve's value at `time`.
[[nodiscard]] float sample_property(const Clip& clip, std::size_t property, float time) noexcept;
// The root motion between two clip times (the clip's own time, `to` may wrap past the end of a looping clip), without what stays in the
// pose: translation in the entity's frame of the start and the yaw change.
struct RootDelta { Vec3 position{}; Quat rotation{}; };
[[nodiscard]] RootDelta root_motion(const Clip& clip, float from, float to);
// Degrees the root turns between two times of a take, more than half a turn too: at most half a one in each eighth of the way.
[[nodiscard]] float root_turn(const Clip& clip, float from, float to);
// The events whose time lies in (from, to], [from, to] with `at_entry` (a state's first step), looping clips crossing their end included, in timeline order.
void events_between(const Clip& clip, float from, float to, std::vector<const ClipEvent*>& out, bool at_entry = false);


}  // namespace jage::animation

JAGE_FP_STRICT_END
