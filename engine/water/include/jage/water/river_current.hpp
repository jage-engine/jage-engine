#pragma once
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/water/water.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::water {

struct RiverStep {
    Vec3 lip{}, foot{};
    float width = 0, height = 0;
};
struct RiverSection {
    Vec3 left, right;
    std::optional<RiverStep> toe{};  // step ending at this section
    float depth = 0;  // zero takes the body's depth
};
struct RiverInput {
    float cell = 1;
    float speed = 1;
    float depth = 1;
    bool infer_drops = true;
    bool fit_sheet = false;
    RiverOutlet outlet = RiverOutlet::None;
    Vec2 drift{};
    std::function<float(Vec3, float)> wet_depth;  // surface point and depth without terrain or obstacles
};
struct RiverCurrent {
    FlowField field;
    std::vector<RiverDrop> drops;
    double wet_area = 0;
};

[[nodiscard]] bool fit_mouth(std::span<RiverSection> sections, Vec3 left, Vec3 right, std::string& error);
[[nodiscard]] bool river_current(std::span<const RiverSection> sections, const RiverInput& input, RiverCurrent& out, std::string& error);

}  // namespace jage::water

JAGE_FP_STRICT_END
