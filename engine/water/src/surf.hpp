// The shore surf in the sampler (manual 37, "Shore surf"): the CPU's twin of shore_profile.slang over the static bodies' ground.
#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "jage/core/fp_strict.hpp"
#include "exposure.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::water {

// A body's surf as its material holds it: bounded, the shares in steps of 1/63.
struct SurfShape {
    double height = 0, wavelength = 24, speed = 6, band = 16, reach = 8, variation = 1, channels = 1;
    // the wave phase frame (manual 37): a step in x and z by rows, the scene's zero there; the waves and noises lie in it
    double phase[4] = {1, 0, 0, 1}, place[2] = {0, 0};
    ExposureRef exposure;  // the map that scales it place by place
    [[nodiscard]] bool present() const noexcept { return height > 0; }
    // over what a crest or the sheet lifts the water
    [[nodiscard]] double bound() const noexcept { return 1.65 * height; }
};
[[nodiscard]] SurfShape surf_shape(const Ocean& ocean) noexcept;
[[nodiscard]] SurfShape surf_shape(const Water& water) noexcept;
// The same in the binding's phase frame: the ocean's at height 0, a lake's at its level.
[[nodiscard]] SurfShape surf_shape(const Ocean& ocean, const OceanBinding& frame) noexcept;
[[nodiscard]] SurfShape surf_shape(const Water& water, const OceanBinding& frame, float level) noexcept;

struct SurfTile;
// The shore fields under some points: one tile a point, null where no surf reaches; read without a lock.
struct SurfTiles {
    std::vector<std::shared_ptr<const SurfTile>> of;
};
// `dry`: the volumes the body stays out of, null for a lake. Any thread between physics steps.
[[nodiscard]] SurfTiles surf_tiles(ecs::World& world, ecs::Entity body, const SurfShape& shape, float level, const std::shared_ptr<const DryVolumes>& dry,
                                   std::span<const double> x, std::span<const double> z);
// The seconds the surf runs on: the world's water clock when it is set.
[[nodiscard]] double surf_seconds(const ecs::World& world, double seconds);

struct SurfLift { double height = 0, slope_x = 0, slope_z = 0, rate = 0; };
// The lift at a point whose tile `tile` is; `slopes` false leaves the slopes 0.
[[nodiscard]] SurfLift surf_lift(const SurfTile* tile, const SurfShape& shape, double seconds, double x, double z, bool slopes);

void release_surf(ecs::World& world);
namespace detail {
// The project whose textures a world's seas and lakes name, for a world without a SceneManager.
void set_surf_project(const ecs::World& world, std::shared_ptr<const platform::ResolvedRoot> root);
void adopt_exposure(ecs::World& world, ecs::Entity body, std::shared_ptr<const ExposureAsset> asset, std::shared_ptr<const std::atomic_bool> ended);
}  // namespace detail
// Ground and field tiles made so far, for tests.
struct SurfBuilds { std::uint64_t ground = 0, field = 0; };
[[nodiscard]] SurfBuilds surf_builds() noexcept;

}  // namespace jage::water

JAGE_FP_STRICT_END
