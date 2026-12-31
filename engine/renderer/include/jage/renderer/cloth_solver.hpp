#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>

#include "jage/scene/mat4.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::ecs { class World; }

namespace jage::renderer {

struct ClothCapsule {
    schema::Vec3 a{}, b{};
    float radius = 0;
};

// A patch of ground under a cloth: the vertices nearest to its point stay on the side its normal shows to.
struct ClothGround {
    schema::Vec3 point{}, normal{};
};

using ClothWeights = std::array<std::pair<std::uint16_t, float>, 8>;

struct ClothMaterial {
    float stretch, shear, bend, damping, thickness, weight;
};

class ClothSolver {
public:
    virtual ~ClothSolver() = default;
    virtual bool create(std::span<const schema::Vec3> rest, std::span<const std::uint32_t> indices,
                        std::span<const float> travel, const ClothMaterial& material, std::span<const ClothWeights> weights) = 0;
    // moved takes the last step's mesh space into this one's: what the entity did in the world since.
    virtual float step(std::span<const schema::Vec3> skin, std::span<const ClothCapsule> capsules, const scene::Mat4& moved,
                       schema::Vec3 wind, schema::Vec3 gravity, float dt, bool coarse, std::span<schema::Vec3> result,
                       std::span<const ClothGround> ground = {}, float metres = 1) = 0;
    virtual void normals(std::span<schema::Vec3> result) const = 0;
};

using ClothSolverFactory = std::unique_ptr<ClothSolver> (*)();
// The client twin registers once at startup, before a surface can bind.
void register_cloth_solver(ClothSolverFactory factory) noexcept;

// One ray against a world's static colliders, registered as the solver is; without one a cloth has no ground.
using ClothGroundRay = bool (*)(const ecs::World& world, schema::Vec3 from, schema::Vec3 to, schema::Vec3& hit, schema::Vec3& normal);
void register_cloth_ground(ClothGroundRay ray) noexcept;
[[nodiscard]] ClothGroundRay cloth_ground() noexcept;

}  // namespace jage::renderer

JAGE_FP_STRICT_END
