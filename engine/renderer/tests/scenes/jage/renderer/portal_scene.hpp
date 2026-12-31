#pragma once
#include "jage/renderer/occlusion_check.hpp"

// The cells-and-portals scene of the probe renderer/portals, the bench scene renderer/portals and the tests (manual 15, "Cells and portals").
namespace jage::renderer {

struct PortalSceneOptions {
    std::uint32_t rooms = 8;           // in a row along -z, 12 m apart, a door between each two
    std::uint32_t props_per_side = 6;  // a square of boxes on each room's floor
    bool cells = true;                 // false: the same rooms without OcclusionCell and OcclusionPortal
};
struct PortalScene {
    ecs::Entity camera, sun;
    std::vector<ecs::Entity> cells, portals, props, panels;  // panels: per door its leaf while it is shut, else null
    std::uint32_t rooms = 0;
    std::uint32_t props_per_room = 0;
};
// Room k spans z from -12k - 6 to -12k + 6, x and y 12 by 4 m; door k joins room k and k + 1 at z = -12k - 6, 2 by 2.5 m, open.
[[nodiscard]] bool build_portal_scene(Renderer& renderer, ecs::World& world, const PortalSceneOptions& options, PortalScene& scene, std::string& error);
// A hall with a dogleg behind the eye. The first panel closes the passage, the second makes its bend.
void build_sun_hall(Renderer& renderer, ecs::World& world, PortalScene& scene);
void sun_hall_settings(RenderSettings& settings, std::string_view tier);
// Shuts or opens door k: its OcclusionPortal's open and a leaf in the doorway while it is shut.
void set_portal_scene_door(ecs::World& world, PortalScene& scene, std::uint32_t door, bool open);
// The camera in room `room`, `back` metres behind its centre, turned `yaw` degrees from -z.
void place_portal_scene_camera(ecs::World& world, const PortalScene& scene, std::uint32_t room, float back, float yaw);


}  // namespace jage::renderer
