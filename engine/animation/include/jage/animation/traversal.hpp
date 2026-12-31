#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/scene/origin.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Traversal (manual chapter 32, "Traversal"): find a ledge ahead, step, vault, mantle or refuse, land through the warp windows.
namespace jage::animation {

struct Definition;

enum class TraversalAction : std::uint8_t { None = 0, Step = 1, Vault = 2, Mantle = 3 };
enum class TraversalRefusal : std::uint8_t {
    None = 0, NoObstacle = 1, NotFacing = 2, NotWalkable = 3, TooLow = 4, TooHigh = 5, LowCeiling = 6, Blocked = 7, NoLanding = 8, NoRoom = 9,
    OutOfReach = 10, NoClip = 11, Busy = 12, Disabled = 13
};
// What a target is placed against: the near edge on the top, or the ground behind a vaulted obstacle.
enum class TraversalAnchor : std::uint8_t { Edge = 0, Landing = 1 };
enum class TraversalEventKind : std::uint8_t { Started = 0, Landed = 1, Refused = 2, Cancelled = 3, Finished = 4 };

// One warp target of an action, placed in the edge's frame (x left, y up, z across the edge onto the top).
struct TraversalTarget {
    TraversalAction action = TraversalAction::Mantle;
    schema::StringId name{};
    TraversalAnchor anchor = TraversalAnchor::Edge;
    schema::Vec3 offset{};
};

// The settings of a character's traversal, on the animator's entity; the mover is MotionWarp's (the capsule) or the entity.
struct Traversal {
    bool enabled = true;
    float reach = 1.2f;                  // metres from the capsule's axis the face ray looks ahead
    float probe_height = 0.1f;           // the face ray's height above the feet
    float facing = 0.5f;                 // the face's inward normal within acos(facing) of the look direction
    float max_slope = 50;                // degrees a top or a landing may tilt and still be stood on
    float flatness = 0.05f;              // metres the top's samples may differ from its rise
    float stand_depth = 0.5f;            // metres of top beyond the edge a step or a mantle needs
    float step_min = 0.2f, step_max = 0.6f;
    float vault_min = 0.8f, vault_max = 1.4f;
    float vault_depth = 0.8f;            // the deepest obstacle a vault crosses
    float landing_distance = 0.6f;       // metres behind a vaulted obstacle the landing is looked for
    float landing_drop = 0.5f;           // the landing within this height of the feet
    float mantle_min = 0.6f, mantle_max = 2.6f;
    float fade = 0.1f;                   // seconds of the cross fade into the action's state
    float vault_clearance = 1.0f;        // free height over a vaulted top: the body crosses it bent
    schema::StringId step_state{}, vault_state{}, mantle_state{};  // the animator states; empty: Step, Vault, Mantle
    float radius = 0, height = 0;        // the capsule; 0: the mover's CharacterMotor, else 0.28 and 1.8
    bool statics_only = false;           // the queries see static colliders alone
    std::uint16_t layers = 0xFFFF;
    schema::Buffer<TraversalTarget, 8> targets;  // the clips' warp targets; empty: the defaults of manual 32
};

struct TraversalEvent {
    TraversalEventKind kind = TraversalEventKind::Started;
    TraversalAction action = TraversalAction::None;
    TraversalRefusal refusal = TraversalRefusal::None;
};

// The running action (predicted). An observer's copy has no `state`.
struct TraversalState {
    TraversalAction action = TraversalAction::None;
    bool active = false;
    bool landed = false;
    schema::EntityRef body{};            // the obstacle's body; none for a streamed block, and after a rollback for one that is no ghost
    bool carried = false;                // the body moves: edge, landing and facing are in its frame, else as a WorldPosition
    std::uint64_t stable_id = 0;         // a static block's record
    schema::Vec3d edge{};                // the near edge on the top
    schema::Vec3d landing{};
    schema::Quatd facing{};              // at the edge
    schema::StringId final_target{};     // the target whose landing ends the warp
    std::int16_t state = -1;             // the action's state in layer 0; -1 while active: a remote character's copy
    bool motor = false;                  // the mover's CharacterMotor was on at the start and comes back on
    std::uint32_t tick = 0;              // AnimatorState.tick before the animation tick: one that stands still ends the action
    schema::Vec3d place{};               // where the action left the mover (scene::place_of): one moved further than 0.5 m by others ends it
    schema::EntityRef mover{};           // the capsule the action moves; none: the animator's own entity
    float phase = 0;                     // the furthest fraction of the clip reached
    std::uint16_t still = 0;             // ticks since it got further: a clip that stands still ends the action
    TraversalRefusal refusal = TraversalRefusal::None;  // the last refusal
    schema::Buffer<TraversalEvent, 4> events{};  // the events of the last tick
};
// On a capsule whose animator is another entity: the action that holds its CharacterMotor off, and so when it comes back on.
struct TraversalHold {
    schema::EntityRef animator{};
    bool held = false;
};

// A query from a standing capsule looking along `forward` (its vertical part is ignored).
struct TraversalQuery {
    schema::Vec3 feet{};
    schema::Vec3 forward{0, 0, 1};
    float radius = 0.28f, height = 1.8f;
    ecs::Entity ignore{};                // the character's own body
    ecs::Entity ignore_below{};          // and what hangs below it (physics::parts_of)
};
struct TraversalPoint { schema::StringId name{}; schema::Vec3 position{}; schema::Quat rotation{}; };
// Every measurement, the decision and the targets; a game reads the obstacle and the numbers for rules of its own.
struct TraversalFind {
    TraversalAction action = TraversalAction::None;
    TraversalRefusal refusal = TraversalRefusal::NoObstacle;
    bool hit = false;
    schema::Vec3 face_point{}, face_normal{};
    float face_distance = 0;             // along `direction` from the capsule's axis
    ecs::Entity obstacle{}, body{};
    std::uint64_t stable_id = 0;
    schema::Vec3 direction{0, 0, 1};     // horizontal, into the face: the facing of the action
    float height = 0;                    // the top's rise above the feet
    float depth = 0;                     // through the obstacle; 0 deeper than a vault crosses
    schema::Vec3 edge{};                 // the near edge on the top in front of the axis
    schema::Vec3 top_normal{0, 1, 0};
    float clearance = 0;                 // free height above the top at the stand point, capped at twice the capsule
    bool landing_found = false;
    schema::Vec3 landing{};
    std::uint8_t axis = 0;               // OutOfReach: the warp's axis (0 x, 1 y, 2 z, 3 turn) and what it asked
    float asked = 0;
    std::array<TraversalPoint, 4> targets{};
    std::uint32_t target_count = 0;
};

[[nodiscard]] std::string_view traversal_action_name(TraversalAction a) noexcept;
[[nodiscard]] std::string_view traversal_refusal_name(TraversalRefusal r) noexcept;
// The settings' targets of an action, or the defaults when the settings have none for it.
[[nodiscard]] std::size_t traversal_targets(const Traversal& t, TraversalAction action, std::span<TraversalTarget> out);
// The queries and the decision, no warp check: what the editor's traversal.query reports.
[[nodiscard]] TraversalFind find_traversal(ecs::World& world, const Traversal& settings, const TraversalQuery& query);
// The same for an animator's character with its clip's warp windows checked; an entity without an Animator gets the geometry.
[[nodiscard]] TraversalFind find_traversal(ecs::World& world, ecs::Entity animator, schema::Vec3 forward);
// Finds and starts the action: warp targets, the state, root motion on, the mover's CharacterMotor off; the refusal otherwise.
TraversalFind start_traversal(ecs::World& world, ecs::Entity animator, schema::Vec3 forward);
// An action runs on the animator: its state owns layer 0 (no motion matching) and the traversal systems alone move the mover.
[[nodiscard]] bool traversal_active(const ecs::World& world, ecs::Entity animator);
// The animator's root motion applies: its own switch, or an action runs (the switch itself is never written).
[[nodiscard]] bool root_motion_on(const ecs::World& world, ecs::Entity animator, const Animator& a);
// Ends a running action at once: the CharacterMotor takes the capsule back where it is, airborne. False when none runs.
bool cancel_traversal(ecs::World& world, ecs::Entity animator);
// The Predicted systems: before the animation tick (events, carried targets, interrupts) and after it (the capsule, the hand-back).
void traversal_before_tick(ecs::World& world);
void traversal_after_tick(ecs::World& world);
// The query of an animator's character: its mover's feet and facing, the capsule of the settings or of its CharacterMotor.
[[nodiscard]] TraversalQuery traversal_query(ecs::World& world, ecs::Entity animator, const Traversal& settings, schema::Vec3 forward);
// The query's probes as line pairs (the editor's debug wires).
void traversal_lines(const TraversalQuery& query, const TraversalFind& find, std::vector<schema::Vec3>& lines);

void link_traversal_components() noexcept;

}  // namespace jage::animation

JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TraversalTarget, "TraversalTarget");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::Traversal, "Traversal");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TraversalEvent, "TraversalEvent");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TraversalState, "TraversalState");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TraversalHold, "TraversalHold");

JAGE_FP_STRICT_END
