#pragma once
#include "jage/renderer/shadow_penumbra.hpp"

namespace jage::renderer {
// Acceptance scenes for variable penumbra (tests, `jage penumbra`, `JAGE_TEST_SCENE_PROBE`).
enum class PenumbraSceneKind : std::uint8_t { SunPole = 0, SunCanopy = 1, SunLow = 2, LocalLamp = 3 };

struct PenumbraScene {
    PenumbraSceneKind kind = PenumbraSceneKind::SunPole;
    ecs::Entity environment{};
    ecs::Entity camera{};
    ecs::Entity light{};
    ecs::Entity caster{};
    schema::Vec3 eye{};
    schema::Vec3 target{};
};

[[nodiscard]] bool parse_penumbra_scene_kind(std::string_view name, PenumbraSceneKind& out) noexcept;
[[nodiscard]] std::string_view penumbra_scene_kind_name(PenumbraSceneKind kind) noexcept;
[[nodiscard]] bool build_penumbra_scene(Renderer& renderer, ecs::World& world, PenumbraSceneKind kind, PenumbraScene& out, std::string& error);

}  // namespace jage::renderer
