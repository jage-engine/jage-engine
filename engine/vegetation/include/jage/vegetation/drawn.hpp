#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/vegetation/vegetation.hpp"

JAGE_FP_STRICT_BEGIN

// The cells a renderer draws, reached without the render twin's header: the C# surface's way in (manual 48, "C#").
namespace jage::renderer { class Renderer; }

namespace jage::vegetation {

inline constexpr std::uint32_t kDrawnStats = 21;
[[nodiscard]] bool has_drawn_cells(const renderer::Renderer& r) noexcept;
[[nodiscard]] bool set_drawn_cells(renderer::Renderer& r, std::int32_t chunk_x, std::int32_t chunk_z, CellRect rect, std::span<const std::uint32_t> cells, std::string& error);
[[nodiscard]] bool get_drawn_cells(const renderer::Renderer& r, std::int32_t chunk_x, std::int32_t chunk_z, CellRect rect, std::vector<std::uint32_t>& out, std::string& error);
// slots, grown slots, blocks, caster blocks, draws, caster draws, instances, casters, grown blocks, frames, gpu, dispatched,
// frame grown, frame pages, waiting blocks, frame bytes, pages uploaded, bytes uploaded; false without drawn cells
[[nodiscard]] bool drawn_stats(const renderer::Renderer& r, std::uint64_t (&out)[kDrawnStats]) noexcept;
inline constexpr std::uint32_t kDrawnLevelValues = 4;
// per level of a plant row its triangles, the metres it starts at, its share of the places and the places the camera drew; false without drawn cells or the row
[[nodiscard]] bool drawn_levels(const renderer::Renderer& r, std::uint32_t plant, std::vector<double>& out);

}  // namespace jage::vegetation

JAGE_FP_STRICT_END
