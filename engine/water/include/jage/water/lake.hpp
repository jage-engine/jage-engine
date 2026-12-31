#pragma once
#include "jage/water/water.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::water {

struct LakeShape {
    struct Edge { Vec2 a, b; };
    std::vector<Edge> edges;  // wet on the left
    std::vector<std::vector<std::uint32_t>> bands;
    Vec2 lo{}, hi{}, scale{};
    std::uint64_t key = 0;
    std::string error;

    [[nodiscard]] std::size_t band(double z) const;
    [[nodiscard]] bool covers(double x, double z, std::size_t* tested = nullptr) const;
    [[nodiscard]] float shore_distance(Vec2 p, float reach) const;
    // Local XZ triples facing up. Zero divisions gives the coarse mesh for collision and queries.
    [[nodiscard]] std::vector<Vec2> triangles(std::uint32_t divisions = 0) const;
};

[[nodiscard]] LakeShape lake_shape(const LakeOutline& outline, Vec2 scale = {1, 1});
[[nodiscard]] std::shared_ptr<const LakeShape> lake_shape_of(const ecs::World& world, const ecs::ChunkView& chunk, std::uint32_t row, Vec3 scale);

}  // namespace jage::water
JAGE_FP_STRICT_END
