#pragma once
#include "jage/renderer/hlod.hpp"

namespace jage::renderer {

// The acceptance scene (`jage hlod scene`, the probe renderer/far-field-proxies): layouts and cameras in manual 15, "Far-field proxies".
enum class HlodLayout : std::uint8_t { Scatter, City, Chapter };
// Room, Window, Forest and Above look at the occluders of `occluders` (manual 15, "Occlusion culling").
enum class HlodCamera : std::uint8_t { Overview, Street, Turn, Box, Open, Room, Window, Forest, Above };
struct HlodSceneSpec {
    std::uint32_t instances = 20000;
    float extent = 4096;
    std::uint32_t variants = 12;
    std::uint32_t seed = 1;
    HlodLayout layout = HlodLayout::Scatter;
    HlodCamera camera = HlodCamera::Overview;
    bool bake = true;  // false: no far-field cells (the proxies none run)
    bool occluders = false;  // a mansion of rooms at the centre, hills and a grove of trunks; no prop inside the mansion
};
// The occluders' mansion: its footprint around the origin, its storeys and the grove's centre and radius
inline constexpr float kMansionX = 48, kMansionZ = 32, kMansionStorey = 4, kGroveX = 220, kGroveRadius = 90;
inline constexpr std::uint32_t kMansionStoreys = 2, kGroveTrunks = 1600, kHills = 10;
// The chapter layout's shape (manual 15, "Far-field proxies"): unique meshes, and the meshes of a kit that share one material
inline constexpr std::uint32_t kChapterMeshes = 4600, kChapterKit = 5, kChapterKitMaterials = 2;
struct HlodPlacement {
    std::uint32_t variant = 0;
    float x = 0, z = 0, yaw = 0, scale = 1;
};
struct HlodCameraPose {
    float x = 0, y = 0, z = 0, pitch = 0, yaw = 0;  // degrees
};
// The side of the scene's square: `extent`, or the city's blocks
[[nodiscard]] float hlod_scene_extent(const HlodSceneSpec& spec) noexcept;
// The spec's distinct meshes: its variants (3 to 48), or the chapter's kChapterMeshes
[[nodiscard]] std::uint32_t hlod_scene_variants(const HlodSceneSpec& spec) noexcept;
// The props, deterministic by the seed
[[nodiscard]] std::vector<HlodPlacement> hlod_scene_placements(const HlodSceneSpec& spec);
// The camera of a frame of the spec's path
[[nodiscard]] HlodCameraPose hlod_scene_camera(const HlodSceneSpec& spec, std::uint32_t frame) noexcept;
[[nodiscard]] bool parse_hlod_layout(std::string_view name, HlodLayout& out) noexcept;
[[nodiscard]] bool parse_hlod_camera(std::string_view name, HlodCamera& out) noexcept;
struct HlodScene {
    std::vector<ecs::Entity> props;
    ecs::Entity ground, camera, sun, box;  // box: the closed house around the box camera
    std::vector<ecs::Entity> occluders;     // the mansion's walls and floors, the hills, the grove's trunks
    std::vector<assets::HlodProxy> proxies;
    std::uint64_t proxy_triangles = 0, source_triangles = 0;  // the proxies', the members' lowest LODs'
    double bake_ms = 0;
};
inline constexpr std::uint64_t kHlodScenePropStable = 0x48534350ull << 32;  // the acceptance scene's props: their stable ids from here
[[nodiscard]] bool build_hlod_scene(Renderer& renderer, ecs::World& world, const HlodSceneSpec& spec, const RenderSettings& settings, HlodScene& out, std::string& error);
// The scene's settings: 320x180 (or `width` x `height`), shadows to 1500 m so the far shadow levels reach past the switch distance
[[nodiscard]] RenderSettings hlod_scene_settings(std::uint32_t width = 320, std::uint32_t height = 180);

}  // namespace jage::renderer
