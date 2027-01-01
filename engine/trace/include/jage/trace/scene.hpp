#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/trace/triangle_tree.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::trace {

using Light = std::array<float, 3>;  // red, green, blue: the share of light that is left
struct Crossing {                    // where a ray meets a surface of a placed mesh
    std::uint32_t item = 0;          // what add() gave
    std::uint32_t triangle = 0;
    double u = 0, v = 0;             // as in Met
    bool front = true;
};
struct Hit {
    double t = 0;
    Vec3 normal;       // of the plane, towards its front, not unit
    Crossing at;
    Light through{};   // what the surface lets pass there; 0 for a solid one
};

// Meshes at their places and a tree over them. Once built, any number of threads may ask it.
class Scene {
public:
    // What a surface lets through where a ray crosses it: nothing, all of it (a hole) or a tint (glass). Asked of the items that say so,
    // from many threads at once; the same crossing always gets the same answer.
    using Surface = std::function<Light(const Crossing&)>;

    // `asks`: the surface function decides; else the mesh is solid. A tree without triangles or a flat matrix takes a number and no place.
    std::uint32_t add(std::shared_ptr<const TriangleTree> tree, const Placed& place, bool asks = false);
    void build(Surface surface = {});

    // The nearest surface with 0 <= t < reach that stops or tints light; a hole is none. `d` has any length, and t counts in it.
    [[nodiscard]] bool nearest(Vec3 o, Vec3 d, double reach, Hit& hit) const;
    // The nearest solid surface, and in `passed` the product of the glass before it, or of all glass where there is none.
    [[nodiscard]] bool nearest_solid(Vec3 o, Vec3 d, double reach, Hit& hit, Light& passed) const;
    // The light that comes through over the whole way: 0 where anything solid stands in it. Any order will do, so it is the faster question.
    [[nodiscard]] Light passes(Vec3 o, Vec3 d, double reach) const;

    [[nodiscard]] std::size_t items() const noexcept { return items_.size(); }
    [[nodiscard]] std::uint64_t triangles() const noexcept;  // as placed
    [[nodiscard]] std::size_t bytes() const noexcept;        // the trees, each mesh once
    [[nodiscard]] const Box& bounds() const noexcept { return tree_.bounds(); }

private:
    struct Item { std::shared_ptr<const TriangleTree> tree; Placed place; bool asks; };
    template <typename Take> void each_hit(Vec3 o, Vec3 d, const double& best, const Take& take) const;
    std::vector<Item> items_;
    std::vector<std::uint32_t> placed_;  // the items the tree holds
    BoxTree tree_;
    Surface surface_;
};

}  // namespace jage::trace

JAGE_FP_STRICT_END
