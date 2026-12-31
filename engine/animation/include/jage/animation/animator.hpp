#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/distance.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/core/fp_strict.hpp"

namespace jage::scene { struct SceneOrigin; }

JAGE_FP_STRICT_BEGIN

// The evaluator (manual chapter 32, "The evaluator"): tier A steps the state machines on the fixed tick, tier B derives the
// blend weights from the parameters, tier C poses the skeleton once per rendered frame.
namespace jage::animation {

// A graph bound to its clips, masks and a skeleton: what every animator of that graph on that rig shares.
struct Definition {
    Graph graph;
    std::uint64_t graph_id = 0;
    Skeleton skeleton;
    std::vector<Clip> clips;                       // one per motion that names a clip
    std::vector<int> motion_clip;                  // motion -> index into clips, -1 for trees and missing clips
    std::vector<ClipBinding> bindings;             // per clip on `skeleton`
    std::vector<Pose> references;                  // per clip: its first frame, the reference of additive layers
    std::vector<std::vector<float>> masks;         // per layer: a weight per bone (empty: every bone)
    std::vector<DistanceCurve> distances;         // by base state, empty keys for ordinary playback
    std::vector<std::string> issues;
    bool has_properties = false;                   // a clip animates component fields
    bool has_parts = false;                        // a state carries parts
    bool strip_layers = false;                     // no layer moves the root
    [[nodiscard]] float motion_length(int motion, std::span<const float> parameters) const;  // seconds
};
// Clips by motion index (null: missing), masks by layer (null: none); `slots` maps a mask's profile slots to bone names (the
// animator's avatar), so a humanoid mask works on any mapped rig.
[[nodiscard]] std::shared_ptr<Definition> build_definition(const Graph& graph, std::uint64_t graph_id, const Skeleton& skeleton, std::span<const Clip* const> motion_clips, std::span<const AvatarMask* const> layer_masks, std::span<const std::pair<std::string, std::string>> slots = {});

// Tier B: the clips a motion plays at the parameters, with their weights (summing to one) and time scales.
struct ClipWeight { int clip = -1; float weight = 0; float time_scale = 1; float cycle_offset = 0; bool mirror = false; };
// The share of each child of a blend tree at the parameters, by its own rule.
void blend_weights(const Motion& tree, std::span<const float> parameters, std::vector<float>& out);
void motion_weights(const Definition& d, int motion, std::span<const float> parameters, float weight, std::vector<ClipWeight>& out);

// Every weighted clip fires its events; `weight` is the clip's share (AnimationEvent.animatorClipInfo.weight).
struct FiredEvent { const ClipEvent* event = nullptr; std::uint16_t layer = 0; std::int16_t state = -1; float clip_time = 0; float weight = 1; };
struct TickResult {
    RootDelta root;
    std::vector<FiredEvent> events;
};
// Motion warping (manual chapter 32, "Motion warping"): the targets and the mover's Transform at the tick's start.
struct WarpInput {
    MotionWarp* warp = nullptr;
    const scene::SceneOrigin* origin = nullptr;  // of the mover's Transform frame; none under a parent or in a world without an origin
    Vec3 position{};
    Quat rotation{};
    Vec3 scale{1, 1, 1};
    std::uint64_t touched = 0;  // the targets a window used this tick, by index
    bool leaving = false;       // the clip is a transition's source: a window it ends is interrupted, not landed
    bool landed = false;        // the last call landed a window: its delta replaces the layer's for the tick
};
// The root motion of the definition's clip `clip` from `from` to `to` (as `root_motion`), its warp windows applied to the targets.
[[nodiscard]] RootDelta warped_root_motion(const Clip& clip, int clip_index, float from, float to, WarpInput& in);
// Sizes the state to the graph and enters every layer's default state.
void reset(const Definition& d, AnimatorState& s);
struct DistanceInput {
    DistanceMatch* match = nullptr;
    Vec3 position{}, velocity{};
    float step = 0;  // unscaled fixed step
    const scene::SceneOrigin* origin = nullptr;  // of the capsule's Transform frame; none under a parent or without an origin
};
// One step of tier A by dt seconds (already scaled by the animator's speed); `shadow_base` ticks layer 0 without root motion or events,
// `base_rate` is a factor on the time of its clips (an uneven gait).
void tick(const Definition& d, AnimatorState& s, double dt, bool root_motion, TickResult& out, WarpInput* warp = nullptr, bool shadow_base = false, DistanceInput distance = {}, double base_rate = 1);
// A property curve's value in the evaluated pose: its path ("child/path:Component.field.x") and the blended value.
struct PropertyValue { const std::string* path = nullptr; float value = 0; };
// Tier C: the local pose at `alpha` between the previous and the current tick (`start_layer`/`end_layer` select a layer slice).
void evaluate(const Definition& d, const AnimatorState& s, float alpha, bool strip_root_motion, Pose& out, std::size_t start_layer = 0, std::size_t end_layer = ~std::size_t{0});
// A clip a layer plays at `alpha`: its share (the shares sum to one), its clip time and the clip seconds it plays per second.
struct PlayingClip { int clip = -1; float weight = 0; float time = 0; float rate = 1; int state = -1; bool timed = false; };  // `timed`: a parameter sets its time
void playing_clips(const Definition& d, const AnimatorState& s, float alpha, std::vector<PlayingClip>& out, std::size_t layer = 0);
// What those clips travel per second in the character's frame: each motion table's loop over its duration, at its rate.
[[nodiscard]] Vec3 travel_velocity(const Definition& d, std::span<const PlayingClip> playing);
// Single-clip travel velocity from its motion table (used by motion matching).
[[nodiscard]] Vec3 clip_travel_velocity(const Clip& clip, float time, float rate);
// The share of those clips whose last marker at or before their time is `plant` and not `lift`; a looping clip wraps.
[[nodiscard]] float marker_contact(const Definition& d, std::span<const PlayingClip> playing, std::string_view plant, std::string_view lift);
// Single-clip marker contact check, reporting whether the clip defines either marker.
[[nodiscard]] float clip_marker_contact(const Clip& clip, float time, std::string_view plant, std::string_view lift, bool& has_markers);
// The property curves at the current tick, blended as the bones are (`start_layer` 1 skips layer 0 when motion matching owns it).
void evaluate_properties(const Definition& d, const AnimatorState& s, std::vector<PropertyValue>& out, std::size_t start_layer = 0);
// A state's length in seconds at its speed (Unity's AnimatorStateInfo.length).
[[nodiscard]] float state_seconds(const Definition& d, std::size_t layer, int state, std::span<const float> parameters);

// Scripting controls (Unity's Animator API in JAGE terms).
[[nodiscard]] int parameter_index(const Definition& d, std::string_view name) noexcept;
bool set_parameter(const Definition& d, AnimatorState& s, int index, float value);
bool set_trigger(const Definition& d, AnimatorState& s, int index, bool on);
[[nodiscard]] float parameter(const AnimatorState& s, int index) noexcept;
// Animator.Play: jumps to a state (a layer-relative or full path, or a name) at a normalised time; -1 keeps the time.
bool play(const Definition& d, AnimatorState& s, int layer, std::string_view state, float normalized_time = -1);
// Animator.CrossFade and CrossFadeInFixedTime.
bool cross_fade(const Definition& d, AnimatorState& s, int layer, std::string_view state, float duration, bool fixed, float offset = 0);
struct StateInfo {
    std::string name, path, tag;
    std::uint32_t name_hash = 0, path_hash = 0, tag_hash = 0;  // CRC-32 (ISO-HDLC) of each UTF-8 string
    double normalized_time = 0;           // whole loops plus the fraction, exact to the double
    float length = 0, speed = 1;
    bool loop = false, valid = false;
};
[[nodiscard]] StateInfo current_state(const Definition& d, const AnimatorState& s, int layer, std::span<const float> parameters);
[[nodiscard]] StateInfo next_state(const Definition& d, const AnimatorState& s, int layer, std::span<const float> parameters);
[[nodiscard]] bool in_transition(const AnimatorState& s, int layer) noexcept;
// A layer's switch and its weight. An off layer stands still, fires no event and costs no pose; the base layer always plays.
[[nodiscard]] bool layer_on(const AnimatorState& s, int layer) noexcept;
[[nodiscard]] float layer_weight(const AnimatorState& s, int layer) noexcept;
void set_layer(AnimatorState& s, int layer, bool on, float weight) noexcept;
// Moves the places of a running state from one version of its graph to the next: layers by name, states by path, parameters by name, and
// layers and states an edit gave another name or group by what is left of it.
void carry_state(const Graph& from, const Definition& to, AnimatorState& s);
// Whether every layer and state has the number in `to` it had in `from`.
[[nodiscard]] bool same_places(const Graph& from, const Graph& to);
// CRC-32 (ISO-HDLC) of the UTF-8 text.
[[nodiscard]] std::uint32_t string_to_hash(std::string_view text) noexcept;

}  // namespace jage::animation

JAGE_FP_STRICT_END
