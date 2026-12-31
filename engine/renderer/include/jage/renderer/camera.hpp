#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/scene/camera2d.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/runtime_texture.hpp"

// Camera math over a Camera and its world matrix (manual chapter 15, "Cameras and render targets").
// Screen points are pixels of the camera's target, viewport points shares of the camera's rect; both have the origin top-left, y down.
namespace jage::renderer {

struct ExtractedCamera;

struct ViewOverride {
    schema::Vec3d position{};
    schema::Quat rotation{};
    float fov = 60, near_plane = 0.1f, far_plane = 1000, focus_distance = 0, roll = 0;
    float focus_weight = 1;  // of focus_distance over the volume's; a focus_distance of 0 leaves the volume's whole
    float aspect = 0, letterbox = 0;
    bool active = false, cut = false, listener_camera = false;
};

void apply_view(ExtractedCamera& camera, const ViewOverride& view) noexcept;
// The focus distance of the frame: the view's by its weight, the volume's by the rest, over 1 / focus.
[[nodiscard]] float blended_focus(const ViewOverride& view, float volume) noexcept;
// apply_view, and the eye of a camera entity with Camera2D goes back onto its pixel grid.
void apply_view_2d(ecs::World& world, ExtractedCamera& camera, const ViewOverride& view) noexcept;
[[nodiscard]] std::uint32_t letterbox_height(const ViewOverride& view, std::uint32_t width, std::uint32_t height) noexcept;

struct Ray {
    schema::Vec3 origin{};
    schema::Vec3 direction{0, 0, -1};  // unit length
    [[nodiscard]] schema::Vec3 at(float distance) const noexcept { return {origin.x + direction.x * distance, origin.y + direction.y * distance, origin.z + direction.z * distance}; }
};

// The pixels a camera covers in a target of `width` x `height`: its viewport rect clamped to the target.
struct PixelRect {
    std::uint32_t x = 0, y = 0, width = 0, height = 0;
    friend bool operator==(const PixelRect&, const PixelRect&) = default;
};
[[nodiscard]] PixelRect camera_pixel_rect(const Camera& camera, std::uint32_t width, std::uint32_t height) noexcept;
// Resolve one view without changing the authored viewport or simulation pose.
[[nodiscard]] bool fit_camera_2d(const scene::Camera2D& grid, std::uint32_t width, std::uint32_t height, Camera& camera, Mat4& world) noexcept;
[[nodiscard]] schema::Vec2 sprite_position_2d(const scene::Camera2D& grid, const scene::Parallax2D& layer, schema::Vec2 eye, schema::Vec2 corner) noexcept;
[[nodiscard]] float camera_aspect(const Camera& camera, std::uint32_t width, std::uint32_t height) noexcept;  // of the pixel rect
[[nodiscard]] Mat4 camera_view(const Mat4& camera_world) noexcept;
[[nodiscard]] Mat4 camera_projection(const Camera& camera, float aspect) noexcept;

// z of a viewport or screen point: world units in front of the camera along its forward axis.
[[nodiscard]] schema::Vec3 world_to_viewport_point(const Camera& camera, const Mat4& camera_world, float aspect, const schema::Vec3& world) noexcept;
[[nodiscard]] schema::Vec3 viewport_to_world_point(const Camera& camera, const Mat4& camera_world, float aspect, const schema::Vec3& viewport) noexcept;
[[nodiscard]] Ray viewport_point_to_ray(const Camera& camera, const Mat4& camera_world, float aspect, const schema::Vec2& viewport) noexcept;
[[nodiscard]] schema::Vec3 screen_to_viewport_point(const Camera& camera, std::uint32_t width, std::uint32_t height, const schema::Vec3& screen) noexcept;
[[nodiscard]] schema::Vec3 viewport_to_screen_point(const Camera& camera, std::uint32_t width, std::uint32_t height, const schema::Vec3& viewport) noexcept;
[[nodiscard]] Ray screen_point_to_ray(const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const schema::Vec2& screen) noexcept;
[[nodiscard]] schema::Vec3 world_to_screen_point(const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const schema::Vec3& world) noexcept;
[[nodiscard]] schema::Vec3 screen_to_world_point(const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const schema::Vec3& screen) noexcept;

// The enabled camera with `main` set and the highest priority (ties: the lowest entity id); null when there is none.
[[nodiscard]] ecs::Entity main_camera(ecs::World& world);
// The enabled cameras without a target texture: none, and the frame stays black (Unity's "No cameras rendering").
[[nodiscard]] std::size_t screen_cameras(ecs::World& world);
[[nodiscard]] std::string no_screen_camera_message(std::string_view where);
// Diagnostic when a camera rendered a scene with instances but drew none of them.
[[nodiscard]] std::string zero_visible_instances_message(std::uint32_t instances);

// A render texture asset (*.rendertexture.json): {"jage-render-texture": 1, "width": w, "height": h, "format": "R16"}.
[[nodiscard]] bool parse_render_texture_asset(const core::json::Value& v, std::uint32_t& width, std::uint32_t& height, std::string& error, TextureFormat* format = nullptr);

// Every enabled camera in render order: target cameras, then screen cameras, each by priority, then entity id.
struct CameraEntry {
    ecs::Entity entity;
    Camera camera;
    Mat4 world;
};
[[nodiscard]] std::vector<CameraEntry> cameras_in_render_order(ecs::World& world);

}  // namespace jage::renderer
