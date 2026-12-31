#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The parts that change how a figure moves (manual chapter 32, "Movement modifiers"): one list of kinds, used by a movement modifier and by
// the states of a graph.
namespace jage::animation {

struct AvatarMaskAssetTag { static constexpr std::string_view name = "avatar_mask"; };  // a .avatarmask.json document
struct MoveModifierAssetTag { static constexpr std::string_view name = "move_modifier"; };  // a .movemod.json document

// --- the values of a part ------------------------------------------------------------------

struct StrengthKey { float at = 0, value = 0; };
// A number of a part over the strength it works at. In a file: one number, [at 0, at 1], or [[strength, value], ...].
struct StrengthValue {
    float low = 1, high = 1;
    schema::Buffer<StrengthKey, 1> keys;  // any: the value runs along them instead, held before the first and after the last
    [[nodiscard]] float at(float strength) const noexcept;
};

enum class MoveAbility : std::uint8_t { Sprint = 0, Jump = 1, Climb = 2, Crouch = 3, Dodge = 4 };
// What the modifiers on a figure leave of its movement: factors on its speeds, what it cannot do now, and where a reaction moves it.
struct MovePace {
    float walk = 1, run = 1, sprint = 1, crouch = 1;
    float acceleration = 1, turning = 1;
    float lowest_speed = 0;               // m/s no factor goes below
    std::uint32_t not_possible = 0;       // a bit per MoveAbility
    float control = 1;                    // 0 to 1: how much of the player's stick counts
    Vec3 push{};                          // m/s a reaction moves it with, in the plane of the world
    Vec3 way{};                           // metres that reaction still has to go
    [[nodiscard]] bool can(MoveAbility what) const noexcept { return (not_possible & (1u << static_cast<std::uint32_t>(what))) == 0; }
    // A speed with its factor, never above `own` and never below the lowest speed.
    [[nodiscard]] float speed(float own, float factor) const noexcept;
};

// The parts of a body, in the order and by the names of body_parts() (avatar.hpp).
enum class BodyPart : std::uint8_t { Hips = 0, Spine = 1, Head = 2, LeftArm = 3, RightArm = 4, LeftFingers = 5, RightFingers = 6, LeftLeg = 7, RightLeg = 8 };
inline constexpr std::size_t kBodyParts = 9;
// What the modifiers on a figure leave of its hold against hits: factors, 1 as it comes.
struct MoveBalance {
    float footing = 1;                    // of the push it can catch with a step
    float hips = 1, spine = 1, head = 1;  // of the strength of the muscles there
    float left_arm = 1, right_arm = 1, left_leg = 1, right_leg = 1;
    [[nodiscard]] float of(BodyPart part) const noexcept;
    void scale(BodyPart part, float factor) noexcept;
    [[nodiscard]] bool own_muscles() const noexcept;
};

// --- the kinds of parts ----------------------------------------------------------------------

enum class PartWhile : std::uint8_t { Always = 0, Standing = 1, Moving = 2 };

struct MovePartKind;
struct MovePart {
    const MovePartKind* kind = nullptr;
    std::shared_ptr<const void> fields;   // of the kind's schema type
    float from = 0;                       // the strength it begins at: its own strength runs from 0 there to 1
    PartWhile when = PartWhile::Always;
    bool only_without_takes = false;      // rests while a recorded take of the same modifier plays
    bool enabled = true;                  // off: it does nothing, and stays in its list
    core::json::Value unread;             // of a part without a kind: what the file holds, written back as it is
};

// One tick of a working part. It keeps nothing of its own: what it does follows from these values, the same on every machine.
struct PartTick {
    const void* fields = nullptr;
    float strength = 1;                   // 0 to 1, from the part's `from` on
    float weight = 1;                     // 0 to 1: how far it has come in; neutral at 0
    std::uint32_t age = 0;                // ticks since it was put on, 1 in its first
    float dt = 0;
    std::uint8_t landed = 0;              // feet that came down in this tick: 1 left, 2 right
    std::uint32_t serial = 0;             // of its modifier, 0 for a part of a state
    float direction = 0;                  // degrees, as it was put on with
    std::uint32_t seed = 0;
    bool leaving = false;                 // its modifier goes out
    bool falls = false, lies = false;     // the figure has a physical assembly; it lies or gets up
    bool fell = false;                    // by a fall of this modifier
};
// A part begins to work or ends, once each, whatever takes it away; a tick run again tells the same again.
struct PartTurn {
    const void* fields = nullptr;
    bool begins = true;
    float strength = 1;                   // the one it goes to; as it ends the last it had
    float weight = 1;                     // once it is all in, whether or not `while` or a recorded take holds it back yet
    std::uint32_t serial = 0;             // of its modifier, 0 for a part of a state
    float direction = 0;
    std::uint32_t seed = 0;
};
// A tag asked of the matcher; those of a modifier stand together, the last modifier's go first.
struct TakesAsk { schema::StringId tag{}; std::uint32_t serial = 0; };
struct PartEvent { schema::StringId name{}; float value = 0; float weight = 1; AnimationEventKind kind = AnimationEventKind::Moment; };
// A modifier that is put on in the place of the one that ran out.
struct PutAsk { std::uint64_t modifier = 0; float strength = 1; float direction = 0; std::uint32_t seed = 0; };
// What a fall asks of the physical assembly: to go limp in this tick, to stay down, to get up.
struct FallAsk { bool drops = false, lies = false, rises = false, no_body = false; float brace = 0; std::uint32_t serial = 0; };  // no_body: it would drop and has no assembly
// What the parts of a figure do to it in a tick, one after the other from the lowest rank to the highest.
struct MoveEffect {
    MovePace pace;
    MoveBalance balance;
    std::vector<TakesAsk> takes;
    std::vector<PartEvent> events;
    std::vector<PutAsk> puts;
    FallAsk fall;
};
// A frame of a working part on the pose, between two ticks.
struct PartPose {
    const void* fields = nullptr;
    float strength = 1, weight = 1;
    float seconds = 0;                    // since it was put on
    float direction = 0;
    std::uint32_t seed = 0;
    const Skeleton* skeleton = nullptr;
};
// Where in a frame's pose a kind works: the graph or the matcher first, then these, then warps, foot placement and IK.
enum class PosePlace : std::uint8_t { None = 0, Layers = 1, Posture = 2, Gait = 3 };
struct MovePartKind {
    std::string_view name;                // as files and commands call it
    std::string_view title;               // as people read it
    std::string_view fields;              // the schema type that holds its fields
    std::string_view doc;
    void (*tick)(const PartTick& at, MoveEffect& out) = nullptr;
    void (*turn)(const PartTurn& at, std::vector<PartEvent>& out) = nullptr;
    bool on_state = true;                 // a state of a graph may carry it too
    PosePlace place = PosePlace::None;
    void (*pose)(const PartPose& at, Pose& pose) = nullptr;
    std::string (*idle)(const void* fields) = nullptr;  // what of its values can do nothing, one sentence; empty: all is well
    float (*seconds)(const void* fields, float strength) = nullptr;  // how long it works, for a kind that has an end of its own
    void (*over)(const PartTurn& at, MoveEffect& out) = nullptr;     // its modifier has run its time
};
[[nodiscard]] core::Registry<MovePartKind>& move_part_kinds();
// The kind of a name, null for none: the one place that knows them all.
[[nodiscard]] const MovePartKind* find_move_part(std::string_view name);
// JAGE_MOVE_PART({.name = "pace", .title = "Pace", .fields = "PacePart", .doc = "...", .tick = &pace_tick});
#define JAGE_MOVE_PART(...) JAGE_REGISTER(::jage::animation::move_part_kinds(), ::jage::animation::MovePartKind __VA_ARGS__)

// --- the engine's kinds ----------------------------------------------------------------------

struct PacePart {
    StrengthValue walk, run, sprint, crouch;
    StrengthValue acceleration, turning;
    schema::Buffer<MoveAbility, 4> not_possible;
};
enum class LayerMode : std::uint8_t { Replace = 0, Add = 1 };
struct LayerPart {
    schema::AssetRef<ClipAssetTag> clip{};
    schema::AssetRef<AnimGraphAssetTag> graph{};   // in place of a clip: a small graph, its parameters read by name
    schema::AssetRef<AvatarMaskAssetTag> mask{};   // none: every bone
    LayerMode mode = LayerMode::Replace;
    StrengthValue weight{.low = 0, .high = 1, .keys = {}};
    StrengthValue speed;
    bool in_step = false;                 // its foot falls go with the figure's
    schema::Buffer<BodyPart, 6> body;     // none: the whole body
};
struct TakeSwap { schema::AssetRef<ClipAssetTag> clip{}, with{}; };
struct TakesPart {
    schema::Buffer<schema::StringId, 2> tags;      // motion matching: rows with one of them, while any fits
    schema::Buffer<TakeSwap, 1> replace;           // a graph: this clip plays in the place of that one
};
enum class SignalAt : std::uint8_t { Start = 0, End = 1, LeftFootDown = 2, RightFootDown = 3, FootDown = 4 };
struct SignalPart {
    schema::StringId event{};
    SignalAt at = SignalAt::Start;
    StrengthValue value{.low = 0, .high = 1, .keys = {}};  // the event's number
};

// The `parts` of a modifier or a state. A part that cannot be read is an issue by its place and name and rests, the others work;
// the list keeps it.
inline constexpr std::size_t kMostParts = 32;
// One part; false with the reason in `error`. `hints` takes what was read although something in it is unknown.
[[nodiscard]] bool part_from_json(const core::json::Value& v, MovePart& out, std::string& error, std::vector<std::string>* hints = nullptr);
[[nodiscard]] core::json::Value part_to_json(const MovePart& part);
// Every field of its kind with its present value, where part_to_json leaves out what is at its default; empty for a part without a kind.
[[nodiscard]] core::json::Value part_fields_json(const MovePart& part);
[[nodiscard]] std::vector<MovePart> parts_from_json(const core::json::Value& list, std::vector<std::string>& issues, bool of_state = false);
// Whether a state of a graph may carry the part; false with the reason and where it belongs.
[[nodiscard]] bool fits_state(const MovePart& part, std::string& error);
[[nodiscard]] core::json::Value parts_to_json(std::span<const MovePart> parts);

}  // namespace jage::animation

JAGE_SCHEMA_TRAITS_NAMED(jage::animation::StrengthKey, "StrengthKey");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::StrengthValue, "StrengthValue");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::MovePace, "MovePace");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::MoveBalance, "MoveBalance");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::PacePart, "PacePart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::LayerPart, "LayerPart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TakeSwap, "TakeSwap");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TakesPart, "TakesPart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::SignalPart, "SignalPart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TakesAsk, "TakesAsk");

JAGE_FP_STRICT_END
