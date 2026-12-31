#pragma once
// physics.step between world.cpp, which steps the world, and simulation.cpp, which adds the system to a simulation.
#include <cstdint>
#include <memory>

namespace jage::ecs {
class World;
}  // namespace jage::ecs
namespace jage::sim {
class Simulation;
}  // namespace jage::sim

namespace jage::scene {
struct OriginMap;
}  // namespace jage::scene
namespace jage::physics {
struct FollowCamera;
}  // namespace jage::physics

namespace jage::physics::detail {

// Jolt's contact cache of every world (world.cpp): body pairs, and manifolds, which are the contact constraints of a step too.
inline constexpr std::uint32_t kMaxBodyPairs = 65536, kMaxContacts = 32768;

// One base step of the world's physics; key is the simulation step the pose history files it under (world.cpp).
void simulation_step(ecs::World& world, float dt, std::uint64_t key);
// a floating origin's move into the world's physics table, when it has one (physics.origin)
void follow_world_origin(ecs::World& world);
// physics.step added to a simulation; the state releases the world's physics with the simulation (simulation.cpp).
std::shared_ptr<void> attach_simulation(sim::Simulation& simulation);
// Every FollowCamera of the world moved once, in entity id order (follow.cpp); physics.follow_camera runs it after physics.step.
void follow_cameras(ecs::World& world, float dt);
// A FollowCamera's spring velocity and heading in the axes of a moved origin (follow.cpp).
void turn_follow_camera(FollowCamera& camera, const scene::OriginMap& map) noexcept;
// The physics section of world snapshots (snapshot.cpp), registered with the world hook so every binary that links physics has it.
void register_snapshot();

}  // namespace jage::physics::detail
