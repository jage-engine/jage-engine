// physics.step in every simulation (manual 35, "Stepping"); the attach state releases the world's physics with the simulation.
#include "step.hpp"

#include <limits>
#include <string>

#include "jage/animation/components.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/physical_animation.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

JAGE_SYSTEM("physics.origin", "physics") {
    s.group(jage::schema::SystemGroup::Simulation).order(std::numeric_limits<std::int32_t>::min() + 1).reads<jage::scene::SceneOrigin>().doc("updates FollowCamera heading and spring velocity on a geodetic floating-origin rotation (bodies and history remain in double world space)");
}

JAGE_SYSTEM("physics.physical_animation", "physics") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(-1100)
        .reads<jage::animation::Animator, jage::animation::RagdollBone, jage::physics::Collider>()
        .writes<jage::animation::PhysicalAnimation, jage::animation::RagdollDrive, jage::animation::AnimatorState,
                jage::animation::MotionMatcher, jage::animation::MotionMatchState, jage::scene::Transform, jage::physics::RigidBody>()
        .doc("samples fixed motor targets, releases hit groups and inertializes the rested pose into the get-up state");
}

JAGE_SYSTEM("physics.step", "physics") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(-1000).writes<jage::scene::Transform, jage::scene::WorldPosition, jage::physics::RigidBody, jage::physics::Joint>().doc("steps the physics world: bodies synced from the components, forces, contacts and events, transforms and velocities written back (manual 35)");
}

namespace jage::physics::detail {

// every Simulation steps physics once per base step, first in the late group, so the game's forces of the step apply in it, then moves its follow cameras
std::shared_ptr<void> attach_simulation(sim::Simulation& simulation) {
    sim::System s = sim::declared("physics.step");
    s.main = [](ecs::World& w, const sim::Tick& tick, void*) { simulation_step(w, static_cast<float>(tick.dt), tick.step); };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "physics", "physics.step: " + error); return nullptr; }
    sim::System drive = sim::declared("physics.physical_animation");
    drive.main = [](ecs::World& w, const sim::Tick& tick, void*) { drive_ragdolls(w, tick.dt); };
    if (simulation.add(std::move(drive), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "physics", "physical animation: " + error); return nullptr; }
    sim::System origin = sim::declared("physics.origin");
    origin.main = [](ecs::World& w, const sim::Tick&, void*) { follow_world_origin(w); };
    if (simulation.add(std::move(origin), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "physics", "physics.origin: " + error); return nullptr; }
    sim::System follow = sim::declared("physics.follow_camera");
    follow.main = [](ecs::World& w, const sim::Tick& tick, void*) { follow_cameras(w, static_cast<float>(tick.dt)); };
    if (simulation.add(std::move(follow), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "physics", "physics.follow_camera: " + error); return nullptr; }
    return std::shared_ptr<void>(new int(0), [w = &simulation.world()](int* p) { release(*w); delete p; });
}

}  // namespace jage::physics::detail
