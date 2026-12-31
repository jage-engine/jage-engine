#pragma once
#include <cstdint>
#include <span>
#include <string>

#include "jage/spline/spline.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
// Where a river ends in another water (manual 36, "Mouths and joins"): its last point on the receiver's wetted edge at the receiver's
// height, and what the water side needs to cut both sheets on one line.
namespace jage::spline {

enum class MouthKind : std::uint8_t { River = 0, Lake = 1, Sea = 2 };

struct SplineMouth {
    schema::EntityRef target{};  // the receiving water, by stable id: it may stream apart from this river
    MouthKind kind = MouthKind::River;
    // written by spline.mouth and by every edit of either water, in world metres
    double level = 0;            // the height both waters share here
    schema::Vec3d end{};         // the river's last point, on the receiver's edge
    schema::Vec3d left{};        // the wet banks beside the end, across the river
    schema::Vec3d right{};
    schema::Vec3d downstream{};  // of length 1, level
    schema::Vec3d edge_left{};   // where the bank lines meet the receiver's edge; an oblique join has a longer span
    schema::Vec3d edge_right{};
};

struct MouthEnd { double level = 0; Vec3d end{}, left{}, right{}, downstream{}, edge_left{}, edge_right{}; };

// `river` ends `width` metres wide in the river along `target`, as wide as its sweep.
[[nodiscard]] bool river_mouth(const Curve& river, double width, const Curve& target, const SplineSweep& target_sweep, MouthEnd& out, std::string& error);
// In a lake whose sheet is the four corners in order round its edge.
[[nodiscard]] bool lake_mouth(const Curve& river, double width, std::span<const Vec3d, 4> sheet, MouthEnd& out, std::string& error);
struct LakeEdge { Vec3d a, b; };
[[nodiscard]] bool lake_mouth(const Curve& river, double width, std::span<const LakeEdge> edges, MouthEnd& out, std::string& error);
// In the sea, which has no edge of its own: the river's last section is the line.
[[nodiscard]] bool sea_mouth(const Curve& river, double width, double level, MouthEnd& out, std::string& error);
// The arc length nearest to a place, measured level.
[[nodiscard]] double nearest_distance(const Curve& curve, double x, double z);
// The last control point moved to `end`.
[[nodiscard]] Curve with_end(const Curve& river, const Vec3d& end);

}  // namespace jage::spline
JAGE_SCHEMA_TRAITS_NAMED(jage::spline::SplineMouth, "SplineMouth");
JAGE_FP_STRICT_END
