#pragma once
#include <cstdint>
#include <span>
#include <vector>

#include "jage/spline/spline.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
// Where a curve drops steeply (manual 36, "Steep stretches"): the level line water keeps before the edge and behind the foot, read by the
// bed a corridor carves and by the river on it, so both stand at one height.
namespace jage::spline {

inline constexpr double kSteepSlope = 0.7071067811865476;  // metres down per metre along: 45 degrees
inline constexpr double kSteepDrop = 0.5;                  // metres a stretch drops at least
inline constexpr double kSteepGap = 1.0;                   // a ledge shorter than this does not part two stretches
inline constexpr double kLevelSlope = 0.25;                // the edge and the foot lie where the line gets flatter than this

struct SteepStretch {
    double from = 0, lip = 0, foot = 0, to = 0;  // arc lengths: the line is level from `from` to the edge and from the foot to `to`
    double top = 0, bottom = 0;                  // its heights at the edge and at the foot, in the curve's space
    bool wall = false;                           // a corridor's drop: the edge and the foot at one place
};

// Water never climbs: before an edge the line is the lowest height so far, behind a foot the highest still to come. A closed curve has none.
class LevelLine {
public:
    [[nodiscard]] static LevelLine of(const Curve& curve, const SplineCorridor* corridor = nullptr);
    [[nodiscard]] std::span<const SteepStretch> steep() const noexcept JAGE_LIFETIMEBOUND { return steep_; }
    [[nodiscard]] bool empty() const noexcept { return steep_.empty(); }
    // The line's height where the curve's own is `y`; `after`: behind a wall that stands at the distance.
    [[nodiscard]] double height(double distance, double y, bool after = false) const noexcept;

private:
    std::vector<SteepStretch> steep_;
    std::vector<double> at_, height_, change_;  // ascending distances (a wall twice), the line there and what it differs by from the curve
    std::vector<std::uint8_t> held_;            // the line holds its own height there
};

// Upright frames of water that keeps the line, at ascending distances; the second of two equal ones stands behind the wall there.
[[nodiscard]] std::vector<Frame> level_frames(const Curve& curve, const LevelLine& line, std::span<const double> distances);

}  // namespace jage::spline
JAGE_FP_STRICT_END
