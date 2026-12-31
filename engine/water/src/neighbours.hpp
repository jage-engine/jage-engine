#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "flow_asset.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::water::detail {

// the scale and strength a body's ripples are drawn at, and whether they differ from the world's
inline float drawn_ripple_scale(float scale) { return std::round(std::clamp(scale, 1.0f, 8.0f)); }
inline float drawn_ripple_strength(float strength) { return std::clamp(strength, 0.0f, 4.0f); }
inline bool own_ripples(const Water& w) { return drawn_ripple_scale(w.ripple_scale) != 1.0f || drawn_ripple_strength(w.ripple_strength) != 1.0f; }

// The world's lakes and rivers read once for all the lakes whose sides ask what they meet (manual 37, "A body's own ripples").
struct Neighbours {
    struct Body {
        ecs::Entity entity;
        const Water* water = nullptr;
        const scene::Transform* transform = nullptr;
        float lo[2], hi[2];     // x and z it can be met in, everywhere for a tilted lake
        std::uint64_t key = 0;  // what a side's answer reads of it
        std::shared_ptr<const RiverFalls> falls = nullptr;  // a river's, whose surface then is that of its rings
        std::shared_ptr<const LakeShape> outline{};
        FlowView sheet{};                                   // a river's baked sheet, drawn in its ribbon's place
    };
    std::shared_ptr<const BodyRows> owner;
    std::vector<Body> bodies;
    std::uint64_t key = 0;  // of them all, whatever their order

    // The key of the bodies the sides of `self` can meet, itself among them, and their rows
    [[nodiscard]] std::uint64_t beside_key(const Body& self) const;
    [[nodiscard]] std::vector<WaterRow> beside(const Body& self) const;
};
// The pointers into the immutable rows live as long as their owner.
[[nodiscard]] Neighbours read_neighbours(ecs::World& world);

// sample_surface over the still water of these rows alone whose surface lies at most `within` metres above or below the point
[[nodiscard]] bool sample_rows(ecs::World& world, std::span<const WaterRow> rows, Vec3 point, float within, SurfaceSample& out);

}  // namespace jage::water::detail

JAGE_FP_STRICT_END
