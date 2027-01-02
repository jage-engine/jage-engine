#pragma once
// An entity's body from its components (world.cpp): the sync makes the bodies with it, a snapshot brings back the missing ones (snapshot.cpp).
#include <map>
#include <memory>
#include <vector>

#include "jolt.hpp"

namespace jage::physics::detail {

// The enabled colliders of one body entity.
struct Pending {
    ecs::Entity body;
    std::vector<ShapeInput> inputs;
    bool valid = true;
};
// The body the components describe now; `hash` is the recipe's identity.
struct BodyPlan {
    ShapeRecipe recipe;
    std::uint64_t hash = 0;
    JPH::RVec3 position = JPH::RVec3::sZero();  // in the world's doubles
    JPH::Quat rotation = JPH::Quat::sIdentity();
    bool parented = false, sheared = false, has_wp = false, importing = false;
};

// What contacts read of a body's colliders, by collider entity id.
struct Surfaces {
    std::vector<Leaf> leaves;
    bool all_triggers = true, any_triggers = false;
    // Manifold reduction merges similar-normal contacts across sub-shapes, which would fold solid and trigger leaves together.
    [[nodiscard]] bool reduce_manifolds() const { return !(any_triggers && leaves.size() > 1); }
};
Surfaces surfaces_of(const ShapeRecipe& recipe);
JPH::ObjectLayer body_layer(const ShapeRecipe& recipe);

// The entity whose body holds a collider: the collider entity itself, its nearest ancestor with a RigidBody, or itself as a static.
ecs::Entity owner_of(ecs::World& world, ecs::Entity collider);
void follow_origin(ecs::World& world, Table& t);
void read_settings(ecs::World& world, Table& t);
// By body entity id; `quiet` reports no unbound material.
std::map<std::uint64_t, Pending> pending_bodies(ecs::World& world, Table& t, bool quiet);
// Test hooks (world.cpp): every sync of the world plans every body, as the reference of Standing; how many bodies the last sync planned.
void plan_every_body(ecs::World& world, bool every);
std::uint32_t planned_bodies(ecs::World& world);
// Takes the inputs of `p`; false: a transform physics cannot use. `ask` as in read_source.
bool plan_body(const OriginFrame& of, ecs::World& world, const Table& t, Pending& p, bool ask, BodyPlan& plan);
// The recipe's shape or null with the reason; a moving body takes no shear.
JPH::RefConst<JPH::Shape> build_planned(const BodyPlan& plan, std::string& error, std::string_view owner_name);
// The Jolt body with this id, active when it moves; null when Jolt has no room.
BodyEntry* make_body(const OriginFrame& of, Table& t, std::uint64_t entity, JPH::BodyID id, const RigidBody& rb, JPH::RVec3 position, JPH::Quat rotation, std::shared_ptr<const ShapeRecipe> recipe, std::uint64_t hash,
                     JPH::RefConst<JPH::Shape> shape);
// How many bodies made at once are worth sorting the broad phase again.
inline constexpr std::uint32_t kOptimizeFrom = 16;

}  // namespace jage::physics::detail
