#pragma once
#include "jage/renderer/scene_clipmap.hpp"

namespace jage::renderer {

// The acceptance scenes (manual 15, "Scene clipmap scenes"): a closed room in the sun, the same room with a window, a slab over the
// ground, and thin walls of 2, 6, 12.5 and 25 cm between a sunlit court and dark cells.
enum class ClipmapSceneKind : std::uint8_t { ClosedRoom, Window, Overhang, ThinWalls, Street };
[[nodiscard]] bool parse_clipmap_scene_kind(std::string_view name, ClipmapSceneKind& out) noexcept;
[[nodiscard]] std::string_view clipmap_scene_kind_name(ClipmapSceneKind kind) noexcept;
// A flat wall the banding measure looks at: its centre, the normal into the room and half extents along the other two axes.
struct ClipmapWall { std::string name; std::array<float, 3> centre{}, normal{}; float half_u = 0, half_v = 0; };
struct ClipmapScene {
    ClipmapSceneKind kind = ClipmapSceneKind::ClosedRoom;
    ecs::Entity camera, environment, sun, mover;
    schema::Vec3 eye{};
    float pitch = 0, yaw = 0;
    // the points the acceptance measures (absolute world): inside, outside, under the slab, behind each thin wall
    std::vector<std::array<float, 6>> probes;  // position xyz, normal xyz
    std::vector<std::string> probe_names;
    std::vector<std::array<float, 6>> interiors;  // closed rooms' inner boxes (lo xyz, hi xyz): the leak measure's
    std::vector<ClipmapWall> walls;
};
[[nodiscard]] bool build_clipmap_scene(Renderer& renderer, ecs::World& world, ClipmapSceneKind kind, ClipmapScene& out, std::string& error);
// Traces rays through the renderer's clipmap as it stands: one frame of `world` with the pass clipmap-probe, then the results.
[[nodiscard]] bool trace_clipmap_rays(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::span<const ClipmapRay> rays, std::vector<ClipmapRayResult>& out,
                                      std::string& error);
// `count` unit directions about `normal`, cosine-distributed: their mean radiance is the irradiance over pi on that normal; the same on every machine.
// A half float's value from its bits; an infinity or a NaN reads as NaN.
[[nodiscard]] double clipmap_half_to_double(std::uint16_t bits) noexcept;
[[nodiscard]] std::vector<std::array<float, 3>> clipmap_cosine_directions(const std::array<float, 3>& normal, std::uint32_t count);
// Level 0's published bounce at a closed room, the camera at its centre: the largest luma inside `room`, the mean of the cells over `margin` m from every interior.
struct ClipmapBounceSides { double inside = 0, outside = 0; std::uint32_t inside_cells = 0, outside_cells = 0; };
[[nodiscard]] bool clipmap_bounce_sides(Renderer& renderer, ecs::World& world, const ClipmapScene& scene, const RenderSettings& settings, std::size_t room, double margin,
                                        ClipmapBounceSides& out, std::string& error);
// Banding on a wall (manual 15, "Scene clipmap scenes"): its sky visibility seen straight on against its 30 cm blur, over the mean.
struct ClipmapBanding {
    float mean = 0, rms = 0, worst = 0;
    std::uint32_t pixels = 0, view_width = 0, view_height = 0;
    std::vector<std::uint8_t> view;  // the wall's pixels as RGBA8, grey on a log scale from 1/64 to 4 times the mean
};
[[nodiscard]] bool clipmap_wall_banding(Renderer& renderer, ecs::World& world, const ClipmapScene& scene, const RenderSettings& settings, std::size_t wall,
                                        ClipmapBanding& out, std::string& error);
// The sky visibility's jumps along a straight path near a recentre and elsewhere, and lit stills around the coarsest level's first
// move (manual 15, "Scene clipmap scenes").
struct ClipmapFlash {
    float mean = 0, near_jump = 0, far_jump = 0, near_pixels = 0, far_pixels = 0, spike = 0;
    std::uint32_t recentres = 0, near_jump_at = 0, spike_at = 0;
    std::int32_t first_coarse = -1;
    std::vector<std::vector<float>> stills;
    std::vector<std::uint32_t> still_at;
};
[[nodiscard]] bool clipmap_flash(Renderer& renderer, ecs::World& world, const ClipmapScene& scene, const RenderSettings& settings, float speed, std::uint32_t frames,
                                 std::uint32_t fps, bool stills, ClipmapFlash& out, std::string& error);
// The light through closed walls per level: the camera in each interior in turn, the largest sky visibility for an upward normal
// (escaped rays weighted by their cosine, 1 under an open sky) of the free cells wholly inside it; cells 0 when none is.
struct ClipmapLeak { float max_visibility = 0; std::uint32_t cells = 0, inside = 0, unbuilt = 0; };  // free cells measured, cells inside, cells without reach
// `shift` moves the camera off each interior's centre, so level edges cross the walls.
[[nodiscard]] bool clipmap_interior_leaks(Renderer& renderer, ecs::World& world, const ClipmapScene& scene, const RenderSettings& settings,
                                          std::vector<std::array<ClipmapLeak, kClipmapMaxLevels>>& out, std::string& error, const schema::Vec3& shift = {});

}  // namespace jage::renderer
