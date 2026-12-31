#pragma once
#include "jage/renderer/cloth_solver.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::physics {

using renderer::ClothCapsule;
using renderer::ClothGround;
using renderer::ClothMaterial;
using renderer::ClothWeights;

// One presentation body. All distances, positions and accelerations use the mesh frame.
class ClothBody final : public renderer::ClothSolver {
public:
    ClothBody();
    ~ClothBody() override;
    bool create(std::span<const schema::Vec3> rest, std::span<const std::uint32_t> indices,
                std::span<const float> travel, const ClothMaterial& material, std::span<const ClothWeights> weights = {}) override;
    float step(std::span<const schema::Vec3> skin, std::span<const ClothCapsule> capsules, const scene::Mat4& moved,
               schema::Vec3 wind, schema::Vec3 gravity, float dt, bool coarse, std::span<schema::Vec3> result,
               std::span<const ClothGround> ground = {}, float metres = 1) override;
    void normals(std::span<schema::Vec3> result) const override;
private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace jage::physics

JAGE_FP_STRICT_END
