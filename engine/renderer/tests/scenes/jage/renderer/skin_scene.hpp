#pragma once
#include "jage/renderer/skin.hpp"

namespace jage::renderer {

enum class SkinSceneKind : std::uint8_t { Head, Ears, Closeup, Silhouette };
struct SkinScene {
    std::uint32_t m_skin = 0, m_ear = 0, m_lit = 0, m_wall = 0, m_dark_skin = 0;
    std::uint64_t head = 0, nose = 0, ear_l = 0, ear_r = 0, wall = 0, dark_wall = 0, sun = 0, fill = 0, camera = 0;
};
[[nodiscard]] bool parse_skin_scene_kind(std::string_view name, SkinSceneKind& out) noexcept;
[[nodiscard]] bool build_skin_scene(class Renderer& renderer, ecs::World& world, SkinSceneKind kind, SkinScene& out, std::string& error);
[[nodiscard]] int cmd_skin_scene(std::span<const std::string_view> args);

}  // namespace jage::renderer
