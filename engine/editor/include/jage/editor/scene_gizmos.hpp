#pragma once

#include <cstdint>
#include <string_view>

#include "jage/editor/session.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

namespace jage::editor {

enum class ComponentIconKind : std::uint8_t {
    None = 0,
    LightDirectional,
    LightPoint,
    LightSpot,
    Camera,
    Audio,
    ReflectionProbe,
    DecalProjector,
    Effect,
};

enum class LightGizmoHandle : std::uint8_t {
    None = 0,
    PointRangePosX,
    PointRangeNegX,
    PointRangePosY,
    PointRangeNegY,
    PointRangePosZ,
    PointRangeNegZ,
    SpotRange,
    SpotAnglePosX,
    SpotAngleNegX,
    SpotAnglePosY,
    SpotAngleNegY,
    SpotInnerPosX,
    SpotInnerPosY,
};

// Single switchable gate for scene component icons and markers.
[[nodiscard]] bool scene_gizmo_icons_visible(const Session& s);
void set_scene_gizmo_icons_visible(Session& s, bool on);

// Camera picture-in-picture preview state and extraction for the selected Camera entity.
[[nodiscard]] bool camera_preview_visible(const Session& s);
void set_camera_preview_visible(Session& s, bool on);
[[nodiscard]] scene::LocalId selected_preview_camera(const Session& s);
[[nodiscard]] bool camera_preview_active(const Session& s);
[[nodiscard]] bool extract_selected_camera(Session& s, renderer::ExtractedCamera& out, std::uint64_t& key_out);

// Component icon classification (None for mesh, sprite, CSG, and plain empty entities).
[[nodiscard]] ComponentIconKind scene_gizmo_icon_kind(const scene::Entity& entity);
[[nodiscard]] std::string_view light_gizmo_handle_name(LightGizmoHandle handle) noexcept;

// Draws scene component icons, selected light/camera/probe/decal gizmos, and draggable light handles.
void paint_scene_gizmos(Session& s, ui::DrawList& out, const ui::Rect& rect);

// Light gizmo handle picking and interactive dragging (one undo step per drag).
[[nodiscard]] LightGizmoHandle pick_light_gizmo_handle(Session& s, const ui::Rect& rect, float x, float y);
[[nodiscard]] bool scene_gizmo_pointer_down(Session& s, const ui::Rect& rect, float x, float y);
[[nodiscard]] bool scene_gizmo_pointer_drag(Session& s, const ui::Rect& rect, float x, float y);
[[nodiscard]] bool scene_gizmo_pointer_up(Session& s);
[[nodiscard]] bool scene_gizmo_dragging(Session& s);
// `free`: no transform handle is under the pointer and the tool takes handles; true when the lit handle changed
[[nodiscard]] bool scene_gizmo_hover(Session& s, const ui::Rect& rect, float x, float y, bool free = true);

// Mounts the live Camera PiP preview card over the Scene view's canvas when a Camera is selected; in the canvas a press on it would pick in the scene.
void build_camera_preview_overlay(Session& s, ui::Element& stage);

}  // namespace jage::editor
