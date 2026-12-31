#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/move_parts.hpp"
#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Animator graphs (manual chapter 32, "Graphs"): parameters, layers, nested state machines, blend trees and transitions
// with Mecanim's semantics, stored as `.animgraph.json` documents (format "jage-anim-graph").
namespace jage::animation {

enum class ParameterType : std::uint8_t { Float = 1, Int = 3, Bool = 4, Trigger = 9 };
struct Parameter { std::string name; ParameterType type = ParameterType::Float; float default_value = 0; };

// The condition grammar shared with visual scripting: one comparison of a parameter.
enum class ConditionMode : std::uint8_t { If = 1, IfNot = 2, Greater = 3, Less = 4, Equals = 6, NotEqual = 7 };
struct Condition { ConditionMode mode = ConditionMode::If; std::string parameter; float threshold = 0; int param = -1; };

enum class Interruption : std::uint8_t { None = 0, Source = 1, Destination = 2, SourceThenDestination = 3, DestinationThenSource = 4 };
struct Transition {
    std::string destination;      // a state or machine path ("Base/Locomotion/Run"); empty with `exit`
    bool exit = false;            // to the parent machine's exit
    std::vector<Condition> conditions;
    bool has_exit_time = false;
    float exit_time = 0.75f;      // normalised
    bool fixed_duration = true;
    float duration = 0.25f;       // seconds, or normalised with fixed_duration off
    float offset = 0;             // normalised start time of the destination
    Interruption interruption = Interruption::None;
    bool ordered_interruption = true;
    bool can_transition_to_self = true;
    bool mute = false, solo = false;
    int target = -1;              // resolved: the destination state, -2 - machine for a machine's entry, -1 for the exit
};

enum class BlendType : std::uint8_t { Simple1D = 0, SimpleDirectional2D = 1, FreeformDirectional2D = 2, FreeformCartesian2D = 3, Direct = 4 };
struct Motion;
struct BlendChild {
    std::uint32_t motion = 0;     // index into Graph::motions
    float threshold = 0;          // 1D
    float position[2] = {0, 0};   // 2D
    float time_scale = 1;
    std::string direct_parameter; // Direct
    int direct_param = -1;
    bool mirror = false;
    float cycle_offset = 0;
};
struct Motion {
    std::string name;
    std::string clip;             // a clip asset id (16 hex digits); empty for a blend tree
    BlendType blend = BlendType::Simple1D;
    std::string parameter, parameter_y;
    int param = -1, param_y = -1;
    std::vector<BlendChild> children;
    bool tree = false;            // a blend tree without clips yet
    float min_threshold = 0, max_threshold = 1;
    bool normalized_blend = true; // Direct: weights normalised
    [[nodiscard]] bool is_tree() const noexcept { return clip.empty() && (tree || !children.empty()); }
};

struct State {
    std::string name;             // unique within its machine
    std::string path;             // full path "Layer/Machine/State", the text of the state's path hash
    int motion = -1;              // index into Graph::motions, -1 an empty state
    float speed = 1;
    std::string speed_parameter{}, cycle_offset_parameter{}, mirror_parameter{}, time_parameter{};
    int speed_param = -1, cycle_offset_param = -1, mirror_param = -1, time_param = -1;
    float cycle_offset = 0;
    bool mirror = false;
    bool write_defaults = true;
    bool root_motion = true;      // per-state opt-in when the animator applies root motion
    std::string tag{};
    std::string distance{};        // start, stop, pivot or landing on a base clip
    std::vector<Transition> transitions{};
    std::vector<MovePart> parts{};  // they work while the state plays, with its weight
    int machine = 0;              // the machine that holds it
};

struct Machine {
    std::string name, path;
    int parent = -1;
    std::vector<int> states{}, machines{};  // into Layer::states and Layer::machines
    int default_state = -1;              // a state index; a default sub-machine resolves to its default state
    std::vector<Transition> any_state{}, entry{};
    std::vector<std::pair<int, std::vector<Transition>>> machine_transitions{};  // from a sub-machine's exit, by machine index
};

enum class LayerBlending : std::uint8_t { Override = 0, Additive = 1 };
struct Layer {
    std::string name;
    float weight = 1;
    bool enabled = true;          // off: the layer stands still and shows nothing; the base layer always plays
    LayerBlending blending = LayerBlending::Override;
    std::string mask;             // an avatar mask asset id, empty for every bone
    std::vector<std::string> body;  // the parts of the body it shows on (avatar.hpp, body_parts), empty for the whole body
    int synced_layer = -1;        // this layer's states use the synced layer's state machine with own motions
    bool sync_timing = false;
    bool ik_pass = false;
    std::vector<Machine> machines;  // machines[0] is the layer's root
    std::vector<State> states;
    std::vector<int> synced_motions;  // a synced layer's motion per state of the source layer
};

struct Graph {
    std::string name;
    std::vector<Parameter> parameters;
    std::vector<Layer> layers;
    std::vector<Motion> motions;
    [[nodiscard]] int parameter(std::string_view name) const noexcept;
    [[nodiscard]] int state(const Layer& layer, std::string_view name_or_path) const noexcept;
};

// Reads a graph and resolves names to indices; every unresolved name is an issue (and the element is inert).
[[nodiscard]] bool graph_from_json(const core::json::Value& v, Graph& out, std::vector<std::string>& issues);
[[nodiscard]] core::json::Value graph_to_json(const Graph& g);
[[nodiscard]] core::json::Value transition_to_json(const Transition& t);

// Avatar masks (`.avatarmask.json`, format "jage-avatar-mask"): a weight per bone path and per profile slot (resolved through the
// animator's avatar); absent bones weigh `default_weight`.
struct AvatarMask { std::vector<std::pair<std::string, float>> bones, slots; float default_weight = 0; };
[[nodiscard]] bool mask_from_json(const core::json::Value& v, AvatarMask& out, std::string& error);
[[nodiscard]] core::json::Value mask_to_json(const AvatarMask& m);

}  // namespace jage::animation

JAGE_FP_STRICT_END
