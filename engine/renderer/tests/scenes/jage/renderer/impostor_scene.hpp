#pragma once
#include "jage/renderer/impostor.hpp"

namespace jage::renderer {

// The procedural tree of the tests (trunk and crossed leaf cards, one atlas material); detmath geometry.
[[nodiscard]] assets::ImpostorPart make_impostor_tree();

// The impostor scene (`jage render impostors`, the probe renderer/impostors): ground, sun, camera, trees.
struct ImpostorScene {
    std::vector<ecs::Entity> entities;  // the ground, then the trees from near to far
    std::vector<ecs::Entity> trees;
    ecs::Entity camera, sun;
    std::uint32_t mesh_tree = 0, material_tree = 0, impostor = 0xFFFFFFFFu;
    std::uint64_t impostor_key = 0;
    assets::ImpostorBlob blob;
    assets::ImpostorTextures textures;  // the GPU encoding for the shader profile in use
    double bake_ms = 0, encode_ms = 0;
};
[[nodiscard]] bool build_impostor_scene(Renderer& renderer, ecs::World& world, ImpostorScene& out, std::string& error, const RenderSettings& settings);
// The test scene's settings (320x180, the 2048 shadow atlas) with a platform profile's keys
[[nodiscard]] RenderSettings impostor_scene_settings(std::string_view profile = {});
// engine/renderer/tests/ref/impostors.rgba (a profile's own: impostors-<profile>.rgba)
[[nodiscard]] std::string impostor_scene_reference_path(std::string_view profile = {});
// The reference rule: Metal within 4 levels everywhere, another backend on all but 0.5 percent of the pixels.
[[nodiscard]] bool impostor_scene_matches_reference(std::span<const std::uint8_t> image, std::span<const std::uint8_t> reference, rhi::Backend backend) noexcept;

}  // namespace jage::renderer
