#pragma once
#include <cstdint>

#include "jage/physics/physics.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Joints (manual 35, "Joints"): two bodies held together by a frame on each, with limits, springs, motors and a breaking load.
namespace jage::physics {

enum class JointKind : std::uint8_t { Fixed = 0, Point = 1, Hinge = 2, SwingTwist = 3, Slider = 4, Distance = 5 };
enum class JointMotorMode : std::uint8_t { Off = 0, Velocity = 1, Position = 2 };

// Holds a frame on body_a (none: this entity) and one on body_b (none: the world) together; frames per manual 35, "Joints".
struct Joint {
    JointKind kind = JointKind::Point;
    schema::EntityRef body_a{};
    schema::EntityRef body_b{};
    Vec3 anchor_a{};
    Quat rotation_a{};
    Vec3 anchor_b{};
    Quat rotation_b{};
    float limit_min = -180;            // degrees about +x: Hinge's angle, SwingTwist's twist; -180 to 0
    float limit_max = 180;             // 0 to 180
    float swing_limit = 180;           // degrees: SwingTwist's cone half angle, 0 to 180
    bool collide_connected = false;    // the two bodies collide with each other
    float travel_min = -1;             // metres: the Slider's way back along +x, up to 0; the Distance's shortest length
    float travel_max = 1;              // metres: the Slider's way along +x, from 0; the Distance's longest length
    float spring_frequency = 0;        // Hz: the limits of a Hinge, Slider or Distance give as a spring; 0: hard
    float spring_damping = 1;          // of critical damping
    JointMotorMode motor = JointMotorMode::Off;  // Hinge and Slider
    float motor_target = 0;            // Position: degrees or metres, within the limits
    float motor_speed = 0;             // Velocity: degrees or metres a second
    float motor_force = 0;             // at most, N m or N; 0: no bound
    float motor_frequency = 2;         // Hz of the spring a Position motor pulls with
    float motor_damping = 1;           // of critical damping
    float break_force = 0;             // N: more takes the joint out; 0: never
    float break_torque = 0;            // N m: more takes the joint out; 0: never
    bool broken = false;               // it broke and holds nothing; false puts it back where the bodies' frames are
    float friction = 0;                // N m against turning: Hinge, SwingTwist
};

struct JointStats {
    std::uint32_t joints = 0;          // joints in the simulation
    std::uint32_t waiting = 0;         // enabled Joint components whose bodies do not exist (yet)
    std::uint64_t made = 0;            // joints made since the start, remade ones included
};
[[nodiscard]] JointStats joint_stats(ecs::World& world);
// True while the joint entity's joint is in the simulation.
[[nodiscard]] bool joint_active(ecs::World& world, ecs::Entity joint);

struct JointState {
    bool active = false;               // the joint is in the simulation
    float position = 0;                // Hinge: degrees; Slider: metres along +x; Distance: metres between the anchors; else 0
    float force = 0, torque = 0;       // N and N m it carried in the last step, limits and motor included
};
[[nodiscard]] JointState joint_state(ecs::World& world, ecs::Entity joint);

// The joint bench (manual 35, "Joints"): `bodies` boxes in chains linked by every kind, or free, falling onto a floor at 60 Hz.
struct JointBenchReport {
    std::uint32_t bodies = 0, joints = 0, steps = 0;
    double step_us = 0;                // mean wall time of a step
    std::uint64_t hash = 0;
    std::uint64_t job_steps = 0;
};
// staged: the upper half's joints are made in a sync before the rest's, so Jolt holds them in another order (the determinism test).
[[nodiscard]] JointBenchReport run_joint_bench(std::uint32_t bodies, std::uint32_t steps, bool jointed, std::uint32_t parallel_bodies = 0, bool staged = false);
// The rotation physics gives an entity's body: a root's Transform, a child's world matrix with a reflection on scale x.
[[nodiscard]] Quat joint_space_rotation(ecs::World& world, ecs::Entity entity);
// The wall time in us of the sync that removes `removed` free bodies while `joints` joints in chains elsewhere stay.
[[nodiscard]] double run_joint_removal_bench(std::uint32_t joints, std::uint32_t removed);

}  // namespace jage::physics

JAGE_SCHEMA_TRAITS_NAMED(jage::physics::Joint, "Joint");

JAGE_FP_STRICT_END
