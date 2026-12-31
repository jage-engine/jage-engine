#pragma once
// How a character moves as its sounds need it: from its motor where this process simulates it, else followed from outside.
#include <cstdint>

#include "jage/audio/spatial.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"

namespace jage::audio {

inline constexpr double kSameLanding = 0.3;  // seconds: a landing a rollback took back and a later step confirms sounds once

struct CharacterMotion {
    bool motor = false;           // it has a CharacterMotor
    bool followed = false;        // another process moves it: its motor's owner-only fields never arrive here
    bool grounded = false;
    float moved = 0;              // metres on the plane since the last look, without what its ground carried it
    float planar = 0;             // m/s on the plane, without its ground's
    float vertical = 0;           // m/s, up positive
    std::uint32_t landings = 0;   // rises by one per landing
    float land_speed = 0;         // m/s downwards at the last one
};

// One character's follower: looked at once a frame, it keeps where the character stood on its ground.
class CharacterFollower {
public:
    template <class Map> void shift(Map&& map) { last_ = map(last_); }  // a floating origin moved
    [[nodiscard]] CharacterMotion look(ecs::World& world, ecs::Entity entity, const physics::CharacterMotor* motor, Vec3 at, double seconds);

private:
    void probe(ecs::World& world, ecs::Entity entity, const physics::CharacterMotor& motor, Vec3 at, CharacterMotion& m);
    Vec3 last_{}, on_ground_{};
    std::uint64_t ground_ = 0;
    bool seen_ = false, grounded_ = false;
    float fall_ = 0, land_speed_ = 0;
    std::uint32_t landings_ = 0;
};

}  // namespace jage::audio
