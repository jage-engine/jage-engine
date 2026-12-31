// The places of the dry volumes' stills, probes and tests (manual 37, "Dry volumes"; dry_capture.cpp).
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/water/water.hpp"

namespace jage::water::detail {

// Pit: two boxes that touch, their walls below the crests; Caisson: a closed mesh in a round wall; Hall: a closed room below the sea with
// a window over it and a tunnel, two boxes; Basin: ground below the sea beside a coast with surf, a mask made from its heights
enum class DryPlace : std::uint8_t { Pit = 0, Caisson = 1, Hall = 2, Basin = 3 };
inline constexpr std::array<const char*, 4> kDryPlaces{"pit", "caisson", "hall", "basin"};

struct DryScene {
    ecs::Entity ocean, camera;
    std::vector<ecs::Entity> volumes, boat_parts;
    std::vector<std::uint64_t> meshes, materials, assets;
};
struct DryEye { std::string name; DryPlace place = DryPlace::Pit; std::array<double, 3> at{}, look{}; float fov = 60; };
[[nodiscard]] std::vector<DryEye> dry_eyes();

// `sky`: the stills' sky and weather, else a sun and an ambient alone
[[nodiscard]] DryScene build_dry_place(ecs::World& w, renderer::Renderer& rnd, DryPlace place, OceanTier tier, bool sky);
void release_dry_place(renderer::Renderer& rnd, const DryScene& scene);
void look_from(ecs::World& w, const DryScene& scene, const DryEye& eye);
void look_down(ecs::World& w, const DryScene& scene, double x, double z, double half);  // orthographic from 80 m, columns along +x, rows along +z
void enable_volumes(ecs::World& w, const DryScene& scene, bool on);
[[nodiscard]] renderer::RenderSettings dry_settings(std::uint32_t width, std::uint32_t height, OceanTier tier);

// One view's nearest sea per pixel with the volumes against without: where the sea without them lies outside every volume the depths
// are the same bits, where it lies inside it is gone and what shows behind it lies outside as well
struct DryCheck { std::uint32_t kept = 0, gone = 0, border = 0, wrong = 0; };
[[nodiscard]] bool check_dry_view(ecs::World& w, renderer::Renderer& rnd, const DryScene& scene, const DryEye& eye, const renderer::RenderSettings& s, DryCheck& out, std::string& error);
// The place from above: the pixels of its dry ground against a frame without an ocean, more than one step of 255 apart as `changed`;
// `sea` the pixels beside it the ocean changes
struct DryGround { std::uint32_t dry = 0, changed = 0, sea = 0; };
[[nodiscard]] bool check_dry_ground(ecs::World& w, renderer::Renderer& rnd, const DryScene& scene, DryPlace place, const renderer::RenderSettings& s, DryGround& out, std::string& error);
// The hall from inside: the pixels its window and those its walls cover that an ocean outside changes
struct DryWindow { std::uint32_t through = 0, inside = 0; };
[[nodiscard]] bool check_dry_window(ecs::World& w, renderer::Renderer& rnd, const DryScene& scene, const DryEye& eye, const renderer::RenderSettings& s, DryWindow& out, std::string& error);

// What the places of other stills share: the faces of a mesh, the light and the camera, frames of one moment, a converged still, its file
[[nodiscard]] schema::Quat look_rotation(double x, double y, double z);
[[nodiscard]] std::uint64_t upload_faces(renderer::Renderer& rnd, const char* name, const std::vector<schema::Vec3>& positions, const std::vector<schema::Vec3>& normals, const std::vector<std::uint32_t>& indices, std::vector<schema::Vec2> uv = {});
[[nodiscard]] ecs::Entity add_stage(ecs::World& w, OceanTier tier, bool sky, float hour = 15.5f, float turned = 0);
[[nodiscard]] bool settle_frames(ecs::World& w, renderer::Renderer& rnd, const renderer::RenderSettings& s, std::vector<std::uint8_t>& px, std::string& error);
[[nodiscard]] bool capture_still(rhi::Device& dev, renderer::Renderer& rnd, ecs::World& w, const renderer::RenderSettings& s, std::vector<std::uint8_t>& px, std::string& error);
[[nodiscard]] bool write_still(const std::string& path, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> pixels, std::string& error);

[[nodiscard]] DryScene build_quay(ecs::World& world, renderer::Renderer& renderer, OceanTier tier, bool fleet, bool sky, std::string& error);

// `jage ocean dry`
int dry_command(std::span<const std::string_view> rest);

}  // namespace jage::water::detail
