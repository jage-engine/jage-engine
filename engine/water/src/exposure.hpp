// The surf exposure map (manual 37, "Surf exposure"): how much of the swell reaches a place of a sea or a lake, from a texture seen
// from above. It scales the height, the foam and the run-up of the shore surf, on the CPU and in the drawn field alike.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/schema/types.hpp"
#include "jage/water/water.hpp"
#include "water_asset.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::water {

// The texture's red channel, rows along +z: 0 no swell, 255 all of it.
struct ExposureTexels {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> values;
};
inline constexpr std::uint32_t kExposureSide = 16384;  // texels a side at most
inline constexpr double kExposureFinest = 0.125;       // m a texel at least

// What a body names: the texture (0 none) and the world rectangle it fills, column 0 at min.x, row 0 at min.y (world z).
struct ExposureRef {
    std::uint64_t asset = 0;
    schema::Vec2 min{}, max{};
};
template <class T> [[nodiscard]] ExposureRef exposure_ref(const T& body) noexcept { return {body.surf_exposure.id, body.surf_exposure_min, body.surf_exposure_max}; }

// A map in its place.
struct SurfExposure {
    double min_x = 0, min_z = 0, max_x = 0, max_z = 0;
    std::shared_ptr<const ExposureTexels> texels;
};
// 0 to 1 between the texels' middles; 1 outside the rectangle, and the last four texels inside it run there.
[[nodiscard]] double surf_exposure_at(const SurfExposure& map, double x, double z) noexcept;

// The texels a square window of `size` cells reads (fsShoreExposure of water_shore.slang); without values the whole window lies open.
struct ExposureWindow {
    float at[4] = {};                  // the first cell's middle in texels from the first texel kept, x and z; texels a cell
    float map[4] = {};                 // the map's corner in texels from the first texel kept; its texels across and down
    std::uint32_t across = 0, down = 0, stride = 0;  // the texels kept; bytes a row, whole words
    std::vector<std::uint8_t> values;
};
[[nodiscard]] ExposureWindow exposure_window(const SurfExposure& map, double x, double z, double cell, std::uint32_t size);

// The map that scales a body's surf now: the named one once it is read, until then the one before it; null for none.
[[nodiscard]] std::shared_ptr<const SurfExposure> surf_exposure(ecs::World& world, ecs::Entity body, const ExposureRef& ref);
// Texels code gives for an asset id, which stay; false (and an Error) for a wrong count or a side above kExposureSide.
bool bind_surf_exposure(std::uint64_t asset, ExposureTexels texels);

namespace detail {
using ExposureAsset = WaterAsset<ExposureTexels>;
// One read per project and asset, in the background unless `immediate`; `done` turns true with its end. Null without texels or a project.
[[nodiscard]] std::shared_ptr<const ExposureAsset> exposure_asset(const std::shared_ptr<const platform::ResolvedRoot>& root, std::uint64_t asset, bool immediate = false,
                                                                  std::shared_ptr<std::atomic_bool>* done = nullptr);
[[nodiscard]] std::uint64_t exposure_version() noexcept;  // moves when a texture is bound or forgotten
void register_exposures();
}  // namespace detail

}  // namespace jage::water

JAGE_FP_STRICT_END
