#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/ecs/snapshot.hpp"
#include "jage/physics/physics.hpp"

// Physics in world snapshots and exact holds of body state (manual 35, "Snapshots").
namespace jage::physics {

// The physics section: ecs::capture and sim::capture add it for a world with bodies, ecs::restore and ecs::fork hand it back.
constexpr std::uint32_t kSnapshotSection = ecs::snapshot_tag("PHYS");
constexpr std::uint32_t kSnapshotSectionVersion = 6;
// The project gravity a world steps with, three floats; a snapshot without the section stepped with the engine's own.
constexpr std::uint32_t kGravitySection = ecs::snapshot_tag("GRAV");
constexpr std::uint32_t kGravitySectionVersion = 1;

// One held body: its entity and Jolt body id, the size of its saved state, and the poses and velocities the next sync compares against.
struct HeldBody {
    std::uint64_t body = 0;
    std::uint32_t id = 0, bytes = 0;
    Vec3 seen_position{}, written_linear{}, written_angular{};
    Vec3d world_position{};
    Quat seen_rotation{}, world_rotation{};
};

// The exact state of some bodies around a temporary pose (a rewind scope): Jolt's own save of each body's pose, velocities, sleep test
// and active flag, and the poses the next sync compares against.
struct BodyHold {
    std::vector<HeldBody> bodies;
    std::vector<std::uint8_t> state;
    void clear() noexcept { bodies.clear(); state.clear(); }
    // room for `count` bodies: a hold within it allocates nothing
    void reserve(std::size_t count);
};

// Appends the body of each entity (body_of, once each) to `out`. restore_bodies puts every held body back bit for bit, so the next step
// is the step of a world whose bodies never moved; a body gone or made again since the hold is skipped.
void hold_bodies(ecs::World& world, std::span<const ecs::Entity> entities, BodyHold& out);
void restore_bodies(ecs::World& world, const BodyHold& held);

}  // namespace jage::physics
