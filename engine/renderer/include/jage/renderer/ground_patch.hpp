#pragma once
#include <cstdint>
#include <span>
#include <vector>

#include "jage/schema/types.hpp"

namespace jage::renderer {

// A cut across a ground patch: its middle, the way from there to the right edge, and how far along the patch it lies.
struct GroundPatchCut {
    schema::Vec3d middle{};
    schema::Vec2 side{1, 0};  // along x and z, metres
    float along = 0;
    bool operator==(const GroundPatchCut& o) const noexcept;
};
// What a ground patch draws with (manual 42, "Ground patches"): a height, a colour and a normal image laid on the terrain along its cuts.
struct GroundPatchDraw {
    std::uint32_t material = 0;    // of the renderer's store, which it does not outlive: its base map, normal, metallic, occlusion and height map
    std::vector<GroundPatchCut> cuts;
    float repeat = 4;              // metres the images' height covers along the patch
    float depth = 0.2f;            // metres between the height map's black and white
    float level = 0.5f;            // the height map's value that lies on the terrain's own surface
    float edge = 0.4f;             // metres over which the patch joins the layers around it
    float water = 0;               // how full its low places stand in dry weather, 0 to 1
    bool ends = true;              // it joins at both ends too; a closed one has none
    std::uint64_t entity = 0;         // world entity that laid the patch, for picking
    bool operator==(const GroundPatchDraw& o) const noexcept;
};

// Cuts across a way of points `width` metres wide, each at right angles to the way through its point; fewer than two points give none.
[[nodiscard]] std::vector<GroundPatchCut> ground_patch_cuts(std::span<const schema::Vec3d> way, float width);

}  // namespace jage::renderer
