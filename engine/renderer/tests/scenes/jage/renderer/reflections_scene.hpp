#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"

// The traced reflections' acceptance scenes (manual 15, "Traced reflections"): `jage reflections`, the tests, the probe.
namespace jage::renderer {

// Hall: strips of floor from mirror to rough before a metal wall, a glowing block out of the picture. Room: closed, metal, one lamp.
// Street: a wet street between houses under a grey sky with lamps.
enum class ReflectionSceneKind : std::uint8_t { Hall, Room, Street };
[[nodiscard]] bool parse_reflection_scene_kind(std::string_view name, ReflectionSceneKind& out) noexcept;
struct ReflectionScene {
    ReflectionSceneKind kind = ReflectionSceneKind::Hall;
    ecs::Entity camera, environment, sun, glow, mover, pane, mirror;  // the mirror: a planar probe over the floor, of no intensity until place_floor_mirror
    schema::Vec3 eye{};
    float pitch = 0, yaw = 0;
};
[[nodiscard]] bool build_reflection_scene(Renderer& renderer, ecs::World& world, ReflectionSceneKind kind, ReflectionScene& out, std::string& error);
// The settings the scenes are measured with: the traced reflections alone, no contact shadows, no ambient occlusion.
[[nodiscard]] RenderSettings reflection_scene_settings();
// The camera's place on its path: `t` metres along the scene and a slow turn with it.
void place_reflection_camera(ecs::World& world, const ReflectionScene& scene, float t);
// Turns the floor's planar probe on and the probes' blending in the settings with it.
void place_floor_mirror(ecs::World& world, const ReflectionScene& scene, RenderSettings& settings);
// GPU milliseconds of the frame's passes, medians over `frames` after a warm-up.
struct ReflectionCost { double trace = 0, reuse = 0, history = 0, capture = 0, prepass = 0, pyramid = 0, cells = 0, forward = 0, frame = 0, span = 0; std::uint64_t bytes = 0; std::uint32_t width = 0, height = 0; std::string reason; };
[[nodiscard]] bool measure_reflections(Renderer& renderer, ecs::World& world, const ReflectionScene& scene, const RenderSettings& settings, std::uint32_t frames, ReflectionCost& out, std::string& error);

}  // namespace jage::renderer
