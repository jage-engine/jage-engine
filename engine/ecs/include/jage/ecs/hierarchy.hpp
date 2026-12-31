#pragma once
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::ecs {

// Parent and Children kept consistent, the cached depth and the cycle rule (manual 06); composition is chapter 11's.
struct Parent {
    schema::EntityRef entity{};
    std::uint32_t depth = 0;  // 0 for a root's direct child
};
struct Children {
    schema::Buffer<schema::EntityRef> entities{};
};

// Sets or clears the parent. Returns false and changes nothing when `parent` is not alive, equals
// the child, or is a descendant of the child (the cycle rule, JAGE docs/24: a rejected no-op).
bool set_parent(World& w, Entity child, Entity parent);  // also false, with an Error, when a link component overflows a row
bool detach(World& w, Entity child);
[[nodiscard]] Entity parent_of(const World& w, Entity child) noexcept;
[[nodiscard]] std::span<const schema::EntityRef> children_of(const World& w JAGE_LIFETIMEBOUND, Entity parent) noexcept;
[[nodiscard]] std::uint32_t depth_of(const World& w, Entity e) noexcept;  // 0 for roots
[[nodiscard]] bool is_descendant(const World& w, Entity e, Entity ancestor) noexcept;

// Destroys an entity and its whole subtree (the ordinary destroy keeps the children as roots).
void destroy_subtree(World& w, Entity root);
// Copies an entity with its whole subtree (instantiate per entity); references inside the subtree point at the copies.
[[nodiscard]] Entity instantiate_subtree(World& w, Entity root);

}  // namespace jage::ecs

JAGE_SCHEMA_TRAITS_NAMED(jage::ecs::Parent, "Parent");
JAGE_SCHEMA_TRAITS_NAMED(jage::ecs::Children, "Children");
