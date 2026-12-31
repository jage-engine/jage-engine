#pragma once
#include <cstdint>
#include <vector>

#include "jage/character/first_person.hpp"
#include "jage/character/top_down.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/window.hpp"
#include "jage/replication/components.hpp"
#include "jage/schema/schema.hpp"

JAGE_FP_STRICT_BEGIN

// The predicted character (manual 27, "Predicted characters"): the character motor of chapter 35 driven by a replicated input.
namespace jage::replication {

class Session;

// The input component a client samples for its character every tick: the motor's input, the jump as a press.
struct CharacterCommand {
    float x = 0, y = 0;          // stick: x towards the heading's left (+X at yaw 0), y forward, length up to 1
    float yaw = 0;               // the camera's yaw the stick is relative to, degrees
    std::uint8_t gait = 2;       // physics::Gait: 0 idle, 1 walk, 2 run, 3 sprint
    InputPress jump{};
};

// The server's word on how fast and how high the character moves (buffs, stamina): written by the server's game code, predicted by its owner.
struct CharacterBonus {
    float speed = 0;             // speed times (1 + speed), -1 to 99
    float jump = 0;              // jump velocity times sqrt(1 + jump), -1 to 99
};

// Absolute first-person look and action inputs replicated alongside CharacterCommand.
struct FirstPersonInput {
    float yaw = 0;                 // world look heading in degrees about +Y, 0 along +Z
    float pitch = 0;               // vertical look angle in degrees, positive looks up
    float view_distance = -1.0f;   // desired hybrid camera distance in metres, negative keeps state.view_distance
    bool crouch = false;           // request the crouched capsule and lowered eye height
    InputPress use{};              // activate the focused UseTarget
    InputPress toggle_view{};      // toggle hybrid view between first-person and follow
};

// Replicated top-down camera heading, distance, click-to-move and target use inputs.
struct TopDownInput {
    float camera_yaw = 0;            // overhead camera azimuth in degrees for ground-relative stick movement
    float camera_distance = -1.0f;   // desired overhead camera distance in metres, negative keeps state.camera_distance
    InputPress move_to{};            // start click-to-move towards target_point
    InputPress use{};                // activate selected_target or nearest in-range UseTarget
    InputPress cancel{};             // cancel active click-to-move and pending approach interaction
    bool target_requested = false;   // true when selected_target was explicitly picked (refuses nearest fallback)
    schema::Vec3d target_point{};    // ground point picked from the overhead camera, in the world's coordinates: scene::to_world of a Transform's
    schema::EntityRef selected_target{};  // UseTarget entity picked from the overhead camera
};

// Unified device sample collected from keyboard, mouse, gamepad and touch for starter-kit controllers.
struct StarterDeviceInput {
    float move_x = 0;
    float move_y = 0;
    float look_dx = 0;
    float look_dy = 0;
    float zoom = 0;
    bool jump = false;
    bool sprint = false;
    bool walk = false;
    bool crouch = false;
    bool use = false;
    bool toggle_view = false;
    bool pointer_primary = false;
    bool pointer_secondary = false;
    bool has_pointer = false;
    float pointer_x = 0;
    float pointer_y = 0;
};

struct StarterInputConfig {
    float mouse_sensitivity = 0.15f;
    float gamepad_look_speed = 160.0f;
    float touch_look_sensitivity = 0.25f;
    float stick_deadzone = 0.15f;
    float viewport_width = 1280.0f;
    float viewport_height = 720.0f;
};

struct TouchTracker {
    std::uint32_t move_id = 0;
    float move_origin_x = 0, move_origin_y = 0;
    std::uint32_t look_id = 0;
    float look_last_x = 0, look_last_y = 0;
    bool has_move = false;
    bool has_look = false;
};

[[nodiscard]] StarterDeviceInput sample_starter_devices(platform::WindowId window, float dt, TouchTracker& touch,
                                                        const StarterInputConfig& config = {}) noexcept;
void apply_first_person_input(const StarterDeviceInput& device, const character::FirstPerson& state,
                              CharacterCommand& cmd, FirstPersonInput& fp_in) noexcept;
void apply_top_down_input(const StarterDeviceInput& device, const character::TopDown& state,
                          CharacterCommand& cmd, TopDownInput& td_in,
                          const character::TopDownPick* pick = nullptr) noexcept;
[[nodiscard]] std::vector<character::CharacterUse> take_character_use_events(const ecs::World& world);

// Every session runs `net.character.motor` in its Predicted group at order 0: each simulated, enabled entity with Transform, CharacterMotor
// and CharacterCommand (and CharacterBonus when it has one) takes one motor step a tick on the server, and on a client its owned one alone.
void install_character_motor(Session& session);

}  // namespace jage::replication

JAGE_SCHEMA_TRAITS_NAMED(jage::replication::CharacterCommand, "CharacterCommand");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::CharacterBonus, "CharacterBonus");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::FirstPersonInput, "FirstPersonInput");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::TopDownInput, "TopDownInput");

JAGE_FP_STRICT_END
