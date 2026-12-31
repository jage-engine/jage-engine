// The places of the waterfalls' stills, their cost, the probe and the tests (manual 37, "Waterfalls"; fall_capture.cpp).
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"

namespace jage::water::detail {

// A river 6 m wide over a cliff at z 0 into a lake, into its own lower reach, into a calm sea: the pool's level is y 0 in each
enum class FallSite : std::uint8_t { Lake = 0, River = 1, Sea = 2 };
inline constexpr std::array<const char*, 3> kFallSites{"lake", "river", "sea"};
struct FallSetup {
    FallSite site = FallSite::Lake;
    OceanTier tier = OceanTier::High;
    float height = 20, strands = 0.5f;
    bool marked = false;  // the ground in one flat colour no water has, without light
    bool sky = false;     // the stills' sky and weather, else a sun and an ambient alone
    bool shade = false;   // under that sky: the hour whose sun stands behind the cliff
    bool sheer = false;   // under that sky: no rock stands in the water's way
    std::uint32_t count = 1;  // rivers like the first beside it, to its right and left by turns, 9 m apart
};
struct FallScene {
    ecs::Entity river, body, camera;  // body: the lake or the ocean
    std::vector<ecs::Entity> beside;  // the other rivers
    std::vector<std::uint64_t> meshes, materials, textures;
};
struct FallEye { std::string name; std::array<double, 3> at{}, look{}; float fov = 60; };
[[nodiscard]] std::vector<FallEye> fall_eyes(float height);

[[nodiscard]] FallScene build_fall_scene(ecs::World& w, renderer::Renderer& rnd, const FallSetup& setup);
void release_fall_scene(renderer::Renderer& rnd, const FallScene& scene);
void look_from(ecs::World& w, const FallScene& scene, const FallEye& eye);
[[nodiscard]] renderer::RenderSettings fall_settings(std::uint32_t width, std::uint32_t height, OceanTier tier);

// Where a point of the world stands in a camera's picture, in pixels; false behind it
[[nodiscard]] bool fall_pixel(const FallEye& eye, const renderer::RenderSettings& s, const core::Vec3d& at, double& column, double& row) noexcept;
// Along the water's middle, over `across` of its width, from the river before the edge down to the pool: the pixels that show the bare
// ground, which a gap between two of its parts leaves; `seen` those the view shows at all, `outline` bare ones just beside the water, `falls` the falls drawn
struct FallJoin { std::uint32_t seen = 0, bare = 0, outline = 0, falls = 0; std::string where; };
[[nodiscard]] bool check_fall_joins(ecs::World& w, renderer::Renderer& rnd, const FallScene& scene, const FallEye& eye, const renderer::RenderSettings& s, double across, FallJoin& out, std::string& error);

// `jage ocean fall`
int fall_command(std::span<const std::string_view> rest);

}  // namespace jage::water::detail
