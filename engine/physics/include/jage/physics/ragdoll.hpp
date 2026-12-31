#pragma once
#include <span>
#include <string>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/assets/skin_fit.hpp"
#include "jage/physics/joints.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::physics {

// Parent-first in character space. Set joint.body_b to the parent's entity when instantiating each non-root part.
struct RagdollPart {
    std::string bone;
    int parent = -1;
    scene::Transform transform{};
    Vec3 bone_scale{1, 1, 1};  // of the bone at rest; the body itself has none
    RigidBody body{};
    Collider collider{};
    Joint joint{};
};
[[nodiscard]] bool build_ragdoll(const animation::Avatar& avatar, float mass, std::vector<RagdollPart>& parts,
                                 std::string& error, const animation::Profile* profile = nullptr);
// Shapes the parts after the skin each carries, given in its bone's space: a capsule from flank to flank where it is no longer than
// thick, a box where it is broader than deep, else a capsule or a sphere. A part without skin keeps its shape; the masses' sum stays.
void fit_ragdoll(std::vector<RagdollPart>& parts, std::span<const std::vector<assets::SkinSpot>> skin);

}  // namespace jage::physics
JAGE_FP_STRICT_END
