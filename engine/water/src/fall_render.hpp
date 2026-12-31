#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "fall_rock.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/scene/components.hpp"
#include "jage/water/fall.hpp"

// What the renderer makes of a river's falls (manual 37, "Waterfalls"): the river's ribbon in reaches, the sheets, the records.
namespace jage::water::detail {

struct FallMesh {
    std::vector<renderer::GpuVertex> vertices;
    std::vector<std::uint32_t> indices;
    schema::Vec3 lo{}, hi{};
};
// Seconds after the edge at which the sheet has closed over the river's ribbon, which ends there.
[[nodiscard]] double sheet_closed(const Fall& fall) noexcept;
// Metres beyond the sheet's sides its loose threads reach, seconds after it began to come apart.
[[nodiscard]] double side_room(double apart) noexcept;
// Metres the cloud over a landing stands high, by what the water brings down.
[[nodiscard]] double cloud_height(const Fall& fall) noexcept;
[[nodiscard]] float pool_reach(const Fall& fall) noexcept;
[[nodiscard]] float carried_foam(const Fall& fall, const core::Vec3d& drift) noexcept;
// The river's frames from its start to where a sheet has closed, then from each foot on, in the entity's space.
[[nodiscard]] std::vector<std::vector<spline::Frame>> river_reaches(const RiverFalls& falls, const scene::Transform& transform);
// Three layers from the rock outwards: TEXCOORD0 metres across and seconds since the edge, TEXCOORD1 speed and metres inside its side, the
// tangent's w how much the rock has torn it, red 1 in the air, green the layer, blue half its thickness; `ledges` where it strikes hardest.
[[nodiscard]] FallMesh sheet_mesh(const Fall& fall, const RockFace* face = nullptr, std::array<Ledge, 4>* ledges = nullptr, bool single = false);
// Of all a sheet's mesh hangs on; what else changes about its pool or its spray keeps the mesh.
[[nodiscard]] std::uint64_t sheet_key(const Fall& fall, const RockFace* face) noexcept;
[[nodiscard]] FallMesh fall_box();
// The parts of the spray share their indices across steps. Only a tail fades in or out.
struct FallDetail {
    float middle = 0, near = 0;
    std::array<std::uint32_t, 3> count{};
    std::array<float, 3> weight{};
    std::uint32_t mesh = 0;
};
[[nodiscard]] FallDetail fall_detail(float pixels, std::uint32_t tier) noexcept;
[[nodiscard]] FallMesh fall_pieces(const FallDetail& detail);
// `drift`: pool_drift of its world now
[[nodiscard]] renderer::GpuWaterFall fall_record(const Fall& fall, const core::Vec3d& drift, const renderer::WaterSurfaceProperties& river, std::uint64_t entity, std::uint32_t index, const std::array<Ledge, 4>& ledges = {}) noexcept;

}  // namespace jage::water::detail
