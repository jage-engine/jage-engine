#pragma once
#include "junction_area.hpp"
#include "junction_mesh.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {

inline constexpr std::uint8_t kOutside = 0xff;

[[nodiscard]] inline bool is_road(std::uint8_t strip) noexcept { return strip <= static_cast<std::uint8_t>(SurfaceStrip::cycle); }
[[nodiscard]] inline bool is_top(std::uint8_t strip) noexcept { return strip != kOutside && !is_road(strip); }

// Heights in metres above the area's own. A point of the carriageway has one; above a kerb or beside a wall a point has several tops.
struct Ground {
    std::int64_t origin = 0;
    // Per point of the mesh.
    std::vector<double> road;
    // Per triangle and corner the top it stands on, and per top its height.
    std::vector<std::array<std::uint32_t, 3>> top_of;
    std::vector<double> top;
};
[[nodiscard]] Ground lay_ground(Work& work, const Mesh& mesh, const std::vector<std::uint8_t>& strip);
// Names every place where the carriageway is steeper than the area may be.
void name_steep(Work& work, const Mesh& mesh, const std::vector<std::uint8_t>& strip, const Ground& ground);
// An arm's cross section at a row, right to left, above the area's own height.
[[nodiscard]] std::array<double, 7> section(const Work& work, std::uint32_t arm, std::size_t row, std::int64_t origin);

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
