#pragma once

#include <array>
#include <memory>
#include <vector>

#include "jage/character/volume.hpp"
#include "jage/physics/physics.hpp"
#include "jage/core/fp_strict.hpp"

namespace jage::animation { struct Definition; struct MoveModifierAssetTag; }

JAGE_FP_STRICT_BEGIN
namespace jage::character {

enum class TraversalKind : std::uint8_t { None, Ledge, Vault, Mantle, Climb, Region };
enum class AirPhase : std::uint8_t { Ground, Jump, Fall, Land };

struct ThirdPersonInput {
    bool crouch = false;
    bool armed = false;
};

// How the motor's velocity stands to the one the input asks for.
enum class MovePhase : std::uint8_t { Stand = 0, Start = 1, Go = 2, Turn = 3, Stop = 4, TurnInPlace = 5, Land = 6 };
struct ThirdPerson {
    float crouch_height = 1.15f;
    float crouch_speed = 1.5f;
    float reach = 1.2f;
    float vault_height = 0.9f;
    float mantle_height = 1.55f;
    float climb_height = 2.4f;
    float climb_speed = 1.5f;
    std::uint32_t movement_tags = 0, crouch_tags = 0, armed_tags = 0;
    std::uint32_t air_tags = 0, walk_tags = 0, run_tags = 0, sprint_tags = 0;
    std::uint32_t start_tags = 0, turn_tags = 0;  // the kind of a start and of a turn, asked for beside the gait's tags
    std::uint32_t stop_tags = 0;           // the kind of a stop, asked for alone while it moves without a wish, 0: the gait's rows stay
    std::uint32_t turn_in_place_tags = 0;  // the kind of a turn on the spot, asked for while a standing body owes the capsule an angle, 0: it turns as the capsule does
    std::uint32_t land_tags = 0;           // the kind of a landing, asked for at the ground contact, 0: the ground's rows alone
    std::uint32_t heavy_land_tags = 0;     // the kind of a landing at heavy_land_speed or faster, in place of land_tags
    float heavy_land_speed = 0;            // m/s downwards at the ground contact, 0: every landing is a light one
    std::uint32_t fall_tags = 0;           // in place of air_tags while it falls, 0: air_tags for the whole flight
    float start_speed = 1;                 // m/s from which no further start is chosen, 0: none is too fast
    float turn_limit = 0;                  // degrees the drawn body may stand off the capsule while a take turns it, 0: it stands as the capsule does
    float turn_return = 0.2f;              // seconds in which the body goes back to the capsule
    bool plant_feet = true;
    bool match_trajectory = true;
    bool armed = false;
    bool crouched = false;
    std::uint8_t gait = 0;
    std::uint8_t last_gait = 0;            // the gait of the last tick with a wish: a stop is one of it
    AirPhase air = AirPhase::Fall;
    std::uint8_t landings = 0;
    bool landed_hard = false;              // the last ground contact came at heavy_land_speed or faster
    schema::AssetRef<animation::MoveModifierAssetTag> land_reaction{};  // a movement modifier a landing puts on it, along its way
    float land_from = 5, land_to = 12;     // m/s downwards at the ground contact: strength 0 and 1 of it
    float height = 0;
    bool settles = false;                  // placed and still without ground under it: it stands until it has fallen for 1.5 m/s
    schema::Vec3 velocity{};
    schema::Vec3 planar{}, wish{};
    float turn = 0;
    float wish_turn = 0;                   // degrees per second the wish goes on turning at, 0: it goes straight on
    schema::Vec4 wish_turns{};             // degrees per second the wish turned at in each of the last four spans, newest first
    schema::Vec3 wish_turning{};           // degrees it turned in the span that runs, the seconds of that, and those since it last turned
    float body_turn = 0;
    MovePhase move = MovePhase::Stand;
    bool taken = false;                    // a start or a turn plays for the wish it was chosen for: no other one is offered
    float taken_for = 0;                   // degrees, the heading that wish asked for
    TraversalKind traversal = TraversalKind::None;
    float phase = 0;
    schema::Vec3d start{}, destination{};  // in the world's coordinates, as a WorldPosition: the same after an origin's move and on every machine
    float crest = 0;                       // the height the crossing rises above `start`
};

// The graph parameter indices drive_animation sets, kept per definition by the caller across ticks.
struct GraphParameters {
    struct Entry {
        std::weak_ptr<const animation::Definition> definition;
        std::array<int, 10> index{};
    };
    std::vector<Entry> entries;
};

void step(ecs::World& world, ecs::Entity entity, scene::Transform& transform, physics::CharacterMotor& motor,
          ThirdPerson& state, const ThirdPersonInput& stance, physics::MotorInput input, float dt, const VolumeSet& volumes = {});
// A character whose `animation::Traversal` is on crosses by its clips, never by the built-in crossing: starts one on a grounded
// forward jump. Adds components, so no row of the world may be held; true when the action runs and the motor is off.
bool start_crossing(ecs::World& world, ecs::Entity entity, const ThirdPersonInput& stance, const physics::MotorInput& input);
[[nodiscard]] bool wants_crossing(const physics::CharacterMotor& motor, const ThirdPerson& state, const ThirdPersonInput& stance, const physics::MotorInput& input);
// Takes a running clip crossing's kind, clip time and velocity into the state; false when none runs.
bool follow_crossing(ecs::World& world, ecs::Entity entity, float dt);
// What the last landing asks of the figure; false for a light one.
struct LandReaction { std::uint64_t modifier = 0; float strength = 0; schema::Vec3 way{}; };
[[nodiscard]] bool land_reaction(const ThirdPerson& state, const physics::CharacterMotor& motor, LandReaction& out) noexcept;
void drive_animation(ecs::World& world, ecs::Entity entity, const ThirdPerson& state, float dt, GraphParameters& parameters);
// Selects Expose on each animator of the query's rows that applies root motion in another mode, writing no other row.
void expose_root_motion(ecs::Query& controllers);
// The stance's share of the standing height, 1 for an entity without a controller and during a crossing.
[[nodiscard]] float stance_scale(const ecs::World& world, ecs::Entity entity);

}  // namespace jage::character

JAGE_SCHEMA_TRAITS_NAMED(jage::character::ThirdPersonInput, "ThirdPersonInput");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::ThirdPerson, "ThirdPerson");

JAGE_FP_STRICT_END
