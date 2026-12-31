#pragma once
#include <vector>

#include "jage/spline/spline.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::spline {

// A height, a colour and a normal image laid on the terrain, along the entity's Spline or on a place (manual 42, "Ground patches").
struct GroundPatch {
    schema::AssetRef<SplineMaterialTag> material{};  // a Lit material: base map, normal map, metallic, occlusion and height map
    float width = 0;              // metres across; 0: the bed of the SplineCorridor on the same entity, 3 without one
    float length = 0;             // metres along the entity's forward axis without a Spline; 0: as long as it is wide
    float repeat = 4;             // metres the images' height covers along the patch
    float depth = 0.2f;           // metres between the height map's black and white
    float level = 0.5f;           // the height map's value that lies on the terrain's own surface
    float edge = 0.4f;            // metres over which the patch joins the layers around it
    float water = 0;              // how full its low places stand in dry weather
    float start = 0, end = 0;     // the arc window in metres; end 0: the whole curve
    std::int32_t order = 0;       // a higher one lies over a lower one
};

// A place across a patch: its middle, half its width as a way to the right, and the metres along it; in the curve's own space.
struct PatchCut { Vec3d middle{}, side{}; double along = 0; };
// The cuts of a patch along a curve, every half metre and closer in a bend; `closed`: it runs around without an end.
[[nodiscard]] std::vector<PatchCut> ground_patch_cuts(const Curve& curve, const GroundPatch& patch, const SplineCorridor* corridor, const SplineSweep* sweep, bool& closed);

}  // namespace jage::spline

JAGE_SCHEMA_TRAITS_NAMED(jage::spline::GroundPatch, "GroundPatch");
JAGE_FP_STRICT_END
