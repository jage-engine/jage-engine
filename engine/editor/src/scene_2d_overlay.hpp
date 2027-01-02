#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/editor/gizmo.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/canvas.hpp"

// 2D Scene view overlays, queries and guides kept in one unit so the gizmo path can move them cleanly.
namespace jage::editor {

struct Scene2DCameraInfo {
    bool has_camera = false;
    scene::LocalId id{};
    float ppu = 16.0f;
    std::uint32_t ref_w = 640, ref_h = 360;
    bool integer_scale = true, pixel_snap = true;
    float pos[2] = {0.0f, 0.0f};
};

struct GamePixelsCamera {
    bool active = false;
    Camera view_camera{};
    double scale = 1.0;
    double base_scale = 1.0;
    std::uint32_t preset_w = 0, preset_h = 0;
    std::uint32_t frame_px_w = 0, frame_px_h = 0;
    float cam_pos[2] = {0.0f, 0.0f};
    Scene2DCameraInfo info{};
};

struct SnapGuide2D {
    int axis = 0;  // 0: vertical line at x = at; 1: horizontal line at y = at
    float at = 0.0f;
    float lo = 0.0f, hi = 0.0f;
    std::string label;
    std::string target_name;
    std::string target_feature;
    std::string source_feature;
};

struct Neighbour2D {
    double lo[2] = {0.0, 0.0};
    double hi[2] = {0.0, 0.0};
    double pivot[2] = {0.0, 0.0};
    std::string name;
};

[[nodiscard]] inline bool game_pixels_active(const Session& s) noexcept { return s.camera.mode_2d && s.view_game_pixels; }

[[nodiscard]] Scene2DCameraInfo scene_2d_camera_info(const Session& s);
[[nodiscard]] GamePixelsCamera game_pixels_camera(Session& s, std::uint32_t view_px_w, std::uint32_t view_px_h, const float* live_cam_pos = nullptr);
[[nodiscard]] Camera effective_scene_camera(Session& s, float width_pts, float height_pts);
[[nodiscard]] bool active_tile_layer_grid(const Session& s, float origin[2], float& cell_size, bool require_selected = false);
[[nodiscard]] bool sprite_world_bounds_2d(Session& s, const scene::Document& doc, scene::LocalId id, double lo[2], double hi[2], double pivot[2]);
void collect_sprite_neighbours_2d(Session& s, const scene::Document& doc, const std::vector<scene::LocalId>& excluded_roots, const double view_lo[2], const double view_hi[2], std::vector<Neighbour2D>& out);
void snap_point_2d(const Session& s, double& x, double& y, double width_m = 0.0, double height_m = 0.0) noexcept;
[[nodiscard]] bool resolve_game_pixels_preset_size(Session& s, std::uint32_t view_w, std::uint32_t view_h, std::uint32_t& out_w, std::uint32_t& out_h);

void set_scene_2d_snap_guides(Session& s, std::vector<SnapGuide2D> guides);
void clear_scene_2d_snap_guides(Session& s);
[[nodiscard]] const std::vector<SnapGuide2D>& scene_2d_snap_guides(Session& s);

[[nodiscard]] float scene_2d_zoom_ratio(Session& s, float view_width_points, float view_height_points, float dpi_scale);
[[nodiscard]] float scene_2d_ortho_for_zoom(const Session& s, float view_height_points, float dpi_scale, float zoom_ratio);
[[nodiscard]] bool entity_rect_size_2d(Session& s, scene::LocalId id, float out_m[2], float out_px[2]);
[[nodiscard]] bool set_entity_rect_size_2d(Session& s, scene::LocalId id, int axis, float metres, std::string& error);
void link_scene_2d_commands() noexcept;

struct Scene2DHandle {
    GizmoHandle handle = GizmoHandle::None;
    scene::LocalId target{};
    float at[3] = {0.0f, 0.0f, 0.0f};
    float origin[3] = {0.0f, 0.0f, 0.0f};
    float axis[3] = {1.0f, 0.0f, 0.0f};
    double world_xy[6] = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    double values[4] = {0.0, 0.0, 0.0, 0.0};
    double extra[2] = {0.0, 0.0};
    int kind = 0;
};

[[nodiscard]] std::vector<Scene2DHandle> scene_2d_component_handles(Session& s, float view_width, float view_height);
[[nodiscard]] bool selected_has_2d_component_handles(Session& s);
[[nodiscard]] bool selection_has_2d_visual_bounds(Session& s);

// Paints active 2D screen overlays (pixel grid, cell grid, Game Pixels frame, snap guides, rect size badge).
void paint_scene_2d_overlay(Session& s, ui::DrawList& out, const ui::Rect& view);
// Number of document entities scanned during the last 2D overlay collection (0 when cached).
[[nodiscard]] std::size_t scene_2d_overlay_last_scanned_entities(const Session& s) noexcept;

// Paints the 2D drop footprint for images dragged into the flat Scene view.
void paint_scene_2d_drop(Session& s, ui::DrawList& out, const ui::Rect& view, const std::array<float, 3>& at, const std::array<float, 2>& size);

}  // namespace jage::editor
