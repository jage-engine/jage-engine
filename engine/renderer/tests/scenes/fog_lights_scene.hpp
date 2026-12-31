// source: own, manual 15 "Lights in the fog"

// The acceptance scenes of the lamps in the fog (manual 15, "Lights in the fog"), for `jage fog-lights`, the probe and the tests.
#pragma once

#include <string>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

// Wall: a spot across the view, a wall in its way. Corridor: ten ceiling lamps, a doorway and the player's flashlight. Yard: lamp posts at night.
// Street: dusk, thirty small warm lamps, eight with shadows.
enum class FogLightScene : std::uint8_t { Wall, Corridor, Yard, Street };
struct FogLightStage {
    ecs::Entity camera, lamp, wall, environment;  // lamp: the wall scene's spot, the street's first lamp, the others' flashlight
};
[[nodiscard]] bool build_fog_light_scene(Renderer& renderer, ecs::World& world, FogLightScene kind, FogLightStage& out, std::string& error);

}  // namespace jage::renderer
