#pragma once
#include <span>

#include "jage/animation/components.hpp"
#include "jage/animation/pose.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Transform constraints (manual chapter 32, "Transform constraints"): the placement the presentation and the editor share.
namespace jage::animation {

// A world matrix as translation, rotation and scale.
[[nodiscard]] Bone bone_of(const Mat4& m) noexcept;
// What the world placements of a constraint read; `sources` holds one entry per `c.sources`, null for a missing entity.
struct ConstraintInputs {
    Bone self{};
    std::span<const Bone* const> sources;
    const Bone* up_object = nullptr;
};
// The entity's world placement under `c`, weights applied; false when the constraint places nothing.
[[nodiscard]] bool constraint_place(const TransformConstraint& c, const ConstraintInputs& in, Bone& out) noexcept;
// `c` with the offsets that keep the entity where it stands (Unity's Activate); Scale has none.
[[nodiscard]] TransformConstraint constraint_activated(const TransformConstraint& c, const ConstraintInputs& in) noexcept;
// `c` with every offset zero (Unity's Zero).
[[nodiscard]] TransformConstraint constraint_zeroed(const TransformConstraint& c) noexcept;
// The z-x-y Euler angles in radians of a rotation (z turns first: q = y * x * z) and back.
[[nodiscard]] Vec3 euler_zxy(Quat q) noexcept;
[[nodiscard]] Quat from_euler_zxy(Vec3 radians) noexcept;

}  // namespace jage::animation

JAGE_FP_STRICT_END
