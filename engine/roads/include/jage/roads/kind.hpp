#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/roads/problem.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

struct Strip {
    std::string type, use, direction;
    double width = 0, height = 0;
    core::json::Object extra;
};

struct Kind {
    std::string name;
    std::vector<Strip> strips;
    double fall = 0.02, max_climb = 0.12, rounding = 6, speed = 50, min_radius = 10, corner = 6;
    double cut = 1, fill = 1.5, wall = 3, bridge = 6, tunnel = 8;
    core::json::Object extra;
};

using Kinds = std::span<const Kind>;
[[nodiscard]] bool railway_kind(const Kind* kind) noexcept;
[[nodiscard]] Kinds ready_kinds();
[[nodiscard]] const Kind* find_kind(std::string_view name, Kinds kinds = {});
bool read_kind(std::string_view text, Kind& kind, Problems& problems);
[[nodiscard]] std::string write_kind(const Kind& kind);

}  // namespace jage::roads
JAGE_FP_STRICT_END
