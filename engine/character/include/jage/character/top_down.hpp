#pragma once

#include <cstdint>

#include "jage/character/first_person.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::character {

// Result of overhead camera ray picking into UseTarget entities or ground surfaces.
struct TopDownPick {
    ecs::Entity target{};
    schema::Vec3 ground_point{};       // as a Transform names it
    bool has_ground = false;
    schema::Vec3d world_point{};       // the same in the world's coordinates, what TopDownInput carries
};

// Step input passed into step_top_down; replicated games sample jage::replication::TopDownInput.
struct TopDownControl {
    float camera_yaw = 0;
    float camera_distance = -1.0f;
    bool move_to = false;
    bool use = false;
    bool cancel = false;
    bool target_requested = false;
    schema::Vec3d target_point{};      // in the world's coordinates
    schema::EntityRef selected_target{};
};

struct TopDown {
    float camera_yaw = 0;
    float camera_pitch = 55.0f;
    float camera_distance = 12.0f;
    float min_distance = 4.0f;
    float max_distance = 24.0f;
    float zoom_speed = 1.0f;
    float arrival_radius = 0.15f;
    float use_range = 3.0f;
    std::uint16_t use_layers = physics::kAllLayers;
    bool approach_on_use = false;
    bool has_destination = false;
    schema::Vec3d destination{};       // in the world's coordinates, as a WorldPosition: the same after an origin's move and on every machine
    schema::EntityRef pending_use{};
    std::uint8_t gait = 0;
    AirPhase air = AirPhase::Fall;
    std::uint8_t landings = 0;
    schema::Vec3 velocity{};
    double stall_time = 0;
    schema::EntityRef carrier{};
    schema::Vec3d carrier_pos{};       // as destination
    schema::EntityRef focus_target{};
    float focus_distance = 0;
    schema::EntityRef last_used{};
    UseOutcome last_outcome = UseOutcome::None;
    std::uint32_t use_count = 0;
};

struct TopDownFixture {
    ecs::Entity floor{};
    ecs::Entity platform{};
    ecs::Entity wall{};
    ecs::Entity obstacle{};
    ecs::Entity target{};
    ecs::Entity blocked_target{};
    ecs::Entity locked_target{};
    ecs::Entity character{};
};

[[nodiscard]] UseHit find_top_down_target(ecs::World& world, ecs::Entity actor, schema::Vec3 origin,
                                          float range, std::uint16_t layers = physics::kAllLayers,
                                          ecs::Entity preferred = {}, bool* saw_blocked = nullptr,
                                          bool* saw_out_of_range = nullptr,
                                          ecs::Query* target_query = nullptr);
void step_top_down(ecs::World& world, ecs::Entity entity, scene::Transform& transform,
                   physics::CharacterMotor& motor, TopDown& state, const TopDownControl* td_input,
                   physics::MotorInput input, float dt, CharacterUse* event = nullptr,
                   bool authoritative = true, ecs::Query* target_query = nullptr);
[[nodiscard]] TopDownFixture make_top_down_fixture(ecs::World& world);

}  // namespace jage::character

JAGE_SCHEMA_TRAITS_NAMED(jage::character::TopDown, "TopDown");

JAGE_FP_STRICT_END
