#pragma once
#include <algorithm>

#include "jage/animation/movement.hpp"
#include "jage/physics/physics.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// What a figure's movement modifiers leave its motor (manual chapter 32, "Movement modifiers"): every controller steps through it.
namespace jage::character {

inline void pace_motor(physics::CharacterMotor& m, const animation::MovePace& p) noexcept {
    m.walk_speed = p.speed(m.walk_speed, p.walk);
    m.run_speed = p.speed(m.run_speed, p.run);
    m.sprint_speed = p.speed(m.sprint_speed, p.sprint);
    for (float* rate : {&m.acceleration, &m.braking, &m.reversal}) *rate *= p.acceleration;
    m.turn_speed *= p.turning;
}
// The motor and its input under the modifiers for as long as this lives; the motor's own values come back with its end.
class Paced {
public:
    Paced(const ecs::World& w, ecs::Entity e, physics::CharacterMotor& m, physics::MotorInput& in) noexcept
        : pace(animation::pace_of(w, e)), walk_speed(m.walk_speed), motor_(m), run_(m.run_speed), sprint_(m.sprint_speed), acceleration_(m.acceleration), braking_(m.braking), reversal_(m.reversal), turn_(m.turn_speed) {
        pace_motor(m, pace);
        if (!pace.can(animation::MoveAbility::Sprint) && in.gait == physics::Gait::Sprint) in.gait = physics::Gait::Run;
        in.control *= pace.control;  // the game may hold a share of its own
        in.push = pace.push;
    }
    ~Paced() {
        motor_.walk_speed = walk_speed;
        motor_.run_speed = run_;
        motor_.sprint_speed = sprint_;
        motor_.acceleration = acceleration_;
        motor_.braking = braking_;
        motor_.reversal = reversal_;
        motor_.turn_speed = turn_;
    }
    Paced(const Paced&) = delete;
    Paced& operator=(const Paced&) = delete;
    [[nodiscard]] bool can(animation::MoveAbility what) const noexcept { return pace.can(what); }
    // The speed of a crouched walk, never above the motor's own walk.
    [[nodiscard]] float crouched(float own) const noexcept { return pace.speed(std::clamp(own, 0.0f, std::max(0.0f, walk_speed)), pace.crouch); }

    const animation::MovePace pace;
    const float walk_speed;  // the motor's own

private:
    physics::CharacterMotor& motor_;
    float run_, sprint_, acceleration_, braking_, reversal_, turn_;
};

}  // namespace jage::character

JAGE_FP_STRICT_END
