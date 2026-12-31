#pragma once

#include <cstdint>

#include "jage/character/third_person.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::character {

enum class UseOutcome : std::uint8_t { None = 0, Activated = 1, Locked = 2, Blocked = 3, OutOfRange = 4 };

// Step input passed into step_first_person; replicated games sample jage::replication::FirstPersonInput.
struct FirstPersonControl {
    float yaw = 0;
    float pitch = 0;
    float view_distance = -1.0f;
    bool crouch = false;
    bool use = false;
    bool toggle_view = false;
};

struct FirstPerson {
    float eye_height = 1.6f;
    float crouch_height = 1.15f;
    float crouch_speed = 1.5f;
    float pitch_limit = 85.0f;
    float use_range = 3.0f;
    std::uint16_t use_layers = physics::kAllLayers;
    float follow_distance = 4.0f;
    float crossover_distance = 0.6f;
    float min_distance = 0.0f;
    float max_distance = 12.0f;
    float zoom_speed = 0.5f;
    float yaw = 0;
    float pitch = 0;
    float view_distance = 0;
    bool crouched = false;
    std::uint8_t gait = 0;
    AirPhase air = AirPhase::Fall;
    std::uint8_t landings = 0;
    float height = 0;
    schema::Vec3 velocity{};
    bool first_person = true;
    schema::EntityRef carrier{};
    float carrier_yaw = 0;
    float carrier_yaw_offset = 0;
    schema::EntityRef focus_target{};
    float focus_distance = 0;
    schema::EntityRef last_used{};
    UseOutcome last_outcome = UseOutcome::None;
    std::uint32_t use_count = 0;
};

struct UseTarget {
    float range = 3.0f;
    bool enabled = true;
    bool locked = false;
    bool line_of_sight = true;
    schema::Vec3 offset{};
    std::uint32_t uses = 0;
    schema::EntityRef last_actor{};
};

struct CharacterUse {
    schema::EntityRef actor{};
    schema::EntityRef target{};
    UseOutcome outcome = UseOutcome::None;
};

struct UseHit {
    ecs::Entity entity{};
    float distance = 0;
};

struct FirstPersonFixture {
    ecs::Entity floor{};
    ecs::Entity platform{};
    ecs::Entity wall{};
    ecs::Entity target{};
    ecs::Entity blocked_target{};
    ecs::Entity locked_target{};
    ecs::Entity character{};
};

[[nodiscard]] schema::Vec3 aim_direction(float yaw_degrees, float pitch_degrees) noexcept;
[[nodiscard]] schema::Vec3 eye_position(const scene::Transform& transform, const physics::CharacterMotor& motor,
                                        const FirstPerson& state) noexcept;
[[nodiscard]] float first_person_stance_scale(const ecs::World& world, ecs::Entity entity) noexcept;
[[nodiscard]] UseHit find_use_target(ecs::World& world, ecs::Entity actor, schema::Vec3 eye, schema::Vec3 direction,
                                     float range, std::uint16_t layers = physics::kAllLayers,
                                     bool* saw_blocked = nullptr, bool* saw_out_of_range = nullptr,
                                     ecs::Query* target_query = nullptr);
void step_first_person(ecs::World& world, ecs::Entity entity, scene::Transform& transform,
                       physics::CharacterMotor& motor, FirstPerson& state, const FirstPersonControl* fp_input,
                       physics::MotorInput input, float dt, CharacterUse* event = nullptr,
                       bool authoritative = true, ecs::Query* target_query = nullptr);
[[nodiscard]] FirstPersonFixture make_first_person_fixture(ecs::World& world);

}  // namespace jage::character

JAGE_SCHEMA_TRAITS_NAMED(jage::character::FirstPerson, "FirstPerson");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::UseTarget, "UseTarget");
JAGE_SCHEMA_TRAITS_NAMED(jage::character::CharacterUse, "CharacterUse");

JAGE_FP_STRICT_END
