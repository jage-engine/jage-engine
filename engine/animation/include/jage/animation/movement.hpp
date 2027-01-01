#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/move_parts.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Movement modifiers (manual chapter 32, "Movement modifiers"): bundles of parts put on a figure for a time, whatever state plays.
namespace jage::animation {

// --- the asset -------------------------------------------------------------------------------

// Parts: until the last of its parts with an end of its own is over.
enum class ModifierHold : std::uint8_t { UntilRemoved = 0, Time = 1, Steps = 2, Parts = 3 };
// What putting it on does while it lies on the figure. Refresh: the new strength, the hold from the start; Stronger: that when the new one is
// stronger; Add: both strengths together, up to 1; Ignore: nothing.
enum class ModifierAgain : std::uint8_t { Refresh = 0, Stronger = 1, Add = 2, Ignore = 3 };
// The component field that holds the strength: `from` there is strength 0, `to` strength 1.
struct StrengthSource {
    std::string component, field;
    float from = 0, to = 1;
    [[nodiscard]] bool empty() const noexcept { return component.empty(); }
};
// `.movemod.json`, format "jage-move-modifier".
struct MoveModifier {
    std::string name;
    std::string group;                    // of the ones in a group the strongest works
    std::int32_t rank = 0;
    float in = 0.25f, out = 0.25f;        // seconds
    ModifierHold hold = ModifierHold::UntilRemoved;
    float hold_seconds = 0;
    std::uint32_t hold_steps = 0;
    ModifierAgain again = ModifierAgain::Refresh;
    StrengthSource strength_from;
    std::vector<MovePart> parts;
};
inline constexpr std::size_t kMostModifiers = 16;  // on a figure at once
// Reads a modifier; false when it is none. A part that cannot be read is an issue by its place and name and rests, the others work.
[[nodiscard]] bool modifier_from_json(const core::json::Value& v, MoveModifier& out, std::vector<std::string>& issues);
[[nodiscard]] core::json::Value modifier_to_json(const MoveModifier& m);

// --- on a figure -----------------------------------------------------------------------------

// A modifier on a figure (tier A). Times are ticks on the figure's own clock, which runs while anything lies on it.
struct ActiveModifier {
    schema::AssetRef<MoveModifierAssetTag> modifier{};
    std::uint32_t serial = 0;             // the order they were put on in; never the same twice on a figure
    float strength = 1;                   // asked for
    float now = 1, before = 1;            // at work in this tick and in the one before: it goes to `strength` within the time to come in
    float from = 0, to = 1;               // how far it has come in: from here to there
    std::uint32_t since = 0;              // the tick that change began at
    float span = 0;                       // and the seconds it takes
    std::uint32_t begun = 0;              // the tick the hold counts from
    std::uint32_t steps = 0;              // feet put down since it had come in
    float direction = 0;                  // degrees: the way of a force in the world, 0 is +z and 90 is +x; on a moving floor against that floor
    schema::EntityRef on{};               // the floor
    float turned = 0;                     // and its own yaw in the last tick
    bool fell = false;                    // the figure lies in a fall of this modifier
    std::uint32_t seed = 0;
    float recorded = 0, recorded_before = 0;  // how far a take of its own stands in for the parts that rest then
    std::uint32_t works = 0;              // a bit for each part that worked after the last tick
    float worked = 0;                     // the strength they were asked for then
    bool leaving = false;
    bool follows = false;                 // a component field holds its strength
};
// The clock of one graph layer of a Layer part (tier A).
struct ModifierLayer {
    std::uint32_t serial = 0;             // of its modifier; of a state's part: 0
    std::uint32_t part = 0;               // its place in the modifier, or its key among the parts of the graph's states
    std::uint16_t layer = 0;
    AnimatorLayerState state;
};
// What the parts of a state did after the last tick: the state a layer of the figure's graph is in or goes to (tier A).
struct LayerParts {
    std::uint16_t layer = 0;
    std::int16_t state = -1;
    std::uint32_t works = 0;              // a bit for each part that worked
    float weight = 0;                     // of the layer, while one works
};
struct MoveModifiers {
    schema::Buffer<ActiveModifier, 2> active;
    schema::Buffer<ModifierLayer, 1> layers;
    schema::Buffer<schema::AssetRef<MoveModifierAssetTag>, 1> follows;  // modifiers whose strength a component field holds
    schema::Buffer<TakesAsk, 2> takes;    // written by the tick, read by the matcher in the next
    schema::Buffer<LayerParts, 1> states; // of a graph whose states carry parts
    schema::AssetRef<AnimGraphAssetTag> states_of{};
    float lowest_speed = 0;               // m/s
    std::uint32_t clock = 0;
    std::uint32_t serials = 0;
    float tick_seconds = 0;
    float still = 0, still_before = 0;    // 1 while the figure stands
    float phase = -1;                     // its place in a pair of steps, below 0 without one
    std::uint8_t feet = 0;                // on the ground in the last tick: 1 left, 2 right
    MovePace pace;                        // written by the tick, read by the controllers
    MoveBalance balance;                  // written by the tick, read by the physical animation
    float step_rate = 1;                  // how fast the clock of its steps runs in the next tick, of its own pace
    float beside = 0, beside_before = 0;  // seconds its steps went further than their own pace since it first limped
    float lead = 0;                       // and how far they are before that within a cycle
};

// Why a part does not show: it is switched off, the strength is below its `from`, the figure stands or moves, a recorded take of the
// same modifier plays, a stronger one of the group works, the modifier goes out, or another part counts in its place.
enum class PartRests : std::uint8_t { Works = 0, Off = 1, BelowFrom = 2, While = 3, BesideTake = 4, WaitsInGroup = 5, GoesOut = 6, Covered = 7 };
struct PartOnFigure {
    std::uint64_t modifier = 0;           // 0: of a state of its graph
    std::uint32_t part = 0;               // its place in the file
    const MovePartKind* kind = nullptr;   // null: a kind this build does not know
    float strength = 0, weight = 0;
    PartRests rests = PartRests::Works;
    std::uint64_t by = 0;                 // the modifier that stands in for it
};
// Every part on a figure after its last tick, from the lowest rank up.
[[nodiscard]] std::vector<PartOnFigure> parts_on(const ecs::World& world, ecs::Entity figure);
[[nodiscard]] std::string_view text_of(PartRests rests) noexcept;

struct PutOptions {
    float strength = 1;
    float direction = 0;                  // degrees in the world, for parts that go somewhere: 0 is +z, 90 is +x
    std::uint32_t seed = 0;
};
// Puts a modifier on a figure, as its `again` says when it lies there already; a figure without the component gets it (a structural change).
// False for a dead entity, an asset that does not load, a figure that holds kMostModifiers already and a strength or direction that is no number.
bool put_modifier(ecs::World& world, ecs::Entity figure, std::uint64_t modifier, const PutOptions& options = {});
// The moving body a figure stands on, null for none; the physics tell it. A reaction's way turns with that floor.
using FloorOf = ecs::Entity (*)(const ecs::World& world, ecs::Entity figure);
void set_floor_of(FloorOf floor) noexcept;
// The way of a modifier in the world, in degrees.
[[nodiscard]] inline float direction_of(const ActiveModifier& modifier) noexcept { return modifier.direction + modifier.turned; }
// A reaction: a modifier with the way of a force, in the plane of the world. Without a way it goes against the figure's facing.
struct ReactOptions {
    float strength = 1;
    std::uint32_t seed = 0;
};
bool react(ecs::World& world, ecs::Entity figure, std::uint64_t modifier, const Vec3& way, const ReactOptions& options = {});
// Away from a place in the world, a blast's; nearer than 5 cm in the plane it goes against the facing too.
bool react_from(ecs::World& world, ecs::Entity figure, std::uint64_t modifier, const Vec3& place, const ReactOptions& options = {});
// Ends the reactions on a figure for a dodge or a roll; control is back in the next tick. False while one of them does not allow it yet, true also when there is none.
bool break_off(ecs::World& world, ecs::Entity figure);
// False when it is not on the figure, or a component field holds its strength.
bool set_modifier_strength(ecs::World& world, ecs::Entity figure, std::uint64_t modifier, float strength);
// It goes out over its `out`; false when it is not on the figure.
bool take_modifier(ecs::World& world, ecs::Entity figure, std::uint64_t modifier);
// The strength at work now, times how far it has come in; 0 when it is not on the figure.
[[nodiscard]] float modifier_strength(const ecs::World& world, ecs::Entity figure, std::uint64_t modifier);
// How far one of a figure's modifiers has come in, 0 to 1.
[[nodiscard]] float modifier_share(const MoveModifiers& figure, const ActiveModifier& modifier) noexcept;
// What a figure's controllers hold themselves to; a figure without modifiers has every factor at 1.
[[nodiscard]] MovePace pace_of(const ecs::World& world, ecs::Entity figure) noexcept;
// What they leave of its hold against hits.
[[nodiscard]] MoveBalance balance_of(const ecs::World& world, ecs::Entity figure) noexcept;

// The start or the end of a part as this machine shows it, once each, whatever a correction, a load or a figure that goes takes back.
// The simulation's own systems read AnimationEvents and never this.
struct SignalShown {
    std::uint64_t number = 0;             // rising from 1, never the same again
    ecs::Entity figure;                   // it may be gone
    schema::StringId name{};
    float value = 0, weight = 1;
    bool begins = false;
};
// Those after the number `after`, the last one a reader has had; each is there for a second of ticks.
[[nodiscard]] std::vector<SignalShown> signals_shown(const ecs::World& world, std::uint64_t after = 0);
// An asset in memory wins over the project's (tools, tests).
void register_modifier(std::uint64_t id, const MoveModifier& modifier);
void forget_modifier(std::uint64_t id);
[[nodiscard]] std::shared_ptr<const MoveModifier> modifier_asset(std::uint64_t id, std::string* error = nullptr);

// What lies on a figure taken together: a row for each thing that is not as it comes, and who makes it so.
enum class TogetherWhat : std::uint8_t {
    Pace = 0,                             // a factor, by its field in MovePace; the factors of the causes multiply to it
    NotPossible = 1,                      // an ability, value 1
    Takes = 2,                            // a tag the matcher is asked for, value 1; the first one asked for stands first
    Clip = 3,                             // a clip by its asset id that plays in the place of one of the graph, and how much of it shows
    Body = 4,                             // a part of the body, or "body" for all of it, and how much of its own movement is covered
    Balance = 5                           // a factor on footing or the muscles of one body part
};
struct TogetherCause { std::uint64_t modifier = 0; float value = 0; };  // 0: the parts of the states that play; the value of its own share
struct TogetherRow {
    TogetherWhat what{};
    std::string name;
    float value = 0;
    std::vector<TogetherCause> causes;    // the highest first; at 0 on a body it lies there and is covered
};
// As the last tick left it; nothing for a figure on which nothing works. For tools: it is worked out anew in every call.
[[nodiscard]] std::vector<TogetherRow> together_on(const ecs::World& world, ecs::Entity figure);

// Tier A by dt seconds for every figure with modifiers (animation.modifiers, right after animation.tick).
void tick_modifiers(ecs::World& world, double dt, bool replay = false);

// The place in a pair of steps, 0 where the left foot comes down, 0.5 where the right one does, by the clip's plant.L and plant.R; a loop
// without them counts from its start. False for a clip that has neither.
[[nodiscard]] bool step_phase(const Clip& clip, float seconds, double& phase);
// The clip's time `steps` pairs of steps after `seconds`, past the clip's end where a loop starts over.
[[nodiscard]] float seconds_after(const Clip& clip, float seconds, double steps);

}  // namespace jage::animation

JAGE_SCHEMA_TRAITS_NAMED(jage::animation::ActiveModifier, "ActiveModifier");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::ModifierLayer, "ModifierLayer");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::LayerParts, "LayerParts");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::MoveModifiers, "MoveModifiers");

JAGE_FP_STRICT_END
