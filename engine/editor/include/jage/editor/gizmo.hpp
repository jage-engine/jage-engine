#pragma once
#include <map>
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/editor/session.hpp"
#include "jage/ui/canvas.hpp"

// The transform gizmos of the scene tools (manual 14, "Transform tools"): move, rotate, scale, rect and the combined
// transform tool, hit-tested in viewport points at a constant on-screen size, every drag a command (gizmo.drag) and one undo step.
namespace jage::editor {

enum class GizmoHandle : std::uint8_t {
    None,
    MoveX, MoveY, MoveZ, MoveXY, MoveYZ, MoveXZ, MoveView,
    RotateX, RotateY, RotateZ, RotateView, RotateFree,
    ScaleX, ScaleY, ScaleZ, ScaleUniform,
    RectLeft, RectRight, RectBottom, RectTop, RectBottomLeft, RectBottomRight, RectTopLeft, RectTopRight, RectMove, RectRotate,
    Vertex,  // no part of the gizmo: a vertex of the selection taken with V held
    // component handles: AudioZone, AudioPortal, audition listener, Light2D, Occluder2D and Camera2D
    ZoneFaceXNeg, ZoneFaceXPos, ZoneFaceYNeg, ZoneFaceYPos, ZoneFaceZNeg, ZoneFaceZPos, ZoneRadius,
    PortalEdgeLeft, PortalEdgeRight, PortalEdgeTop, PortalEdgeBottom, AuditionListener,
    Light2DRange, Light2DDirection, Light2DConePos, Light2DConeNeg,
    Occluder2DA, Occluder2DB,
    Camera2DFrameLeft, Camera2DFrameRight, Camera2DFrameBottom, Camera2DFrameTop,
    Camera2DOffset,
    Camera2DMarginLeft, Camera2DMarginRight, Camera2DMarginBottom, Camera2DMarginTop,
};
[[nodiscard]] bool component_handle(GizmoHandle h) noexcept;
[[nodiscard]] bool component_2d_handle(GizmoHandle h) noexcept;
[[nodiscard]] std::string_view handle_name(GizmoHandle h) noexcept;  // "move-x", "rotate-view", "rect-top-left", "" for None
[[nodiscard]] bool parse_handle(std::string_view name, GizmoHandle& out) noexcept;

inline constexpr float kGizmoPoints = 80;     // the length of an axis handle on screen
inline constexpr float kGizmoTolerance = 8;   // how far from a handle a pointer still hits it, in points

// Where the gizmo of the active tool stands: at the handle position (view.pivot), along world or the primary's axes (view.space).
struct GizmoFrame {
    bool valid = false;
    float origin[3] = {0, 0, 0};
    float axes[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    float size = 1;            // the world length that is kGizmoPoints on screen at the origin
    // the rect tool: the axis plane facing the camera most (normal axis n, in-plane axes u and v) and the selection's bounds in it
    int n = 1, u = 0, v = 2;
    float centre[3] = {0, 0, 0};  // the rect's centre in the world
    float rect[4] = {-0.5f, -0.5f, 0.5f, 0.5f};  // u0 v0 u1 v1 about the centre
    bool tool = true;          // the active tool's handles stand; false: only component handles (the selection tool)
    bool ground = false;       // something on the ground: the arrows, the plane between x and z and the ring about y, whatever the active tool
    bool components = false;   // component handles stand: one selected entity with an AudioZone or an AudioPortal, or the audition runs
};

// The gizmo of `s.tool` for the selection in a viewport of width x height points, with the component handles of any tool, else invalid.
// `dragging`: a drag runs, so a centre the drag turns or scales about stays where it was grabbed.
[[nodiscard]] GizmoFrame gizmo_frame(Session& s, float width, float height, bool dragging = false);
// A move gizmo standing at a world point along `axes` (null: the world's), sized for a viewport `height` points high: the spline tool's.
[[nodiscard]] GizmoFrame gizmo_frame_at(Session& s, const float origin[3], const float axes[3][3], float height);
// The metres a move handle's drag from (x0, y0) to (x, y) moves, rounded to the move step as the move tool's when `snap`.
[[nodiscard]] bool gizmo_move(Session& s, const GizmoFrame& f, GizmoHandle handle, float width, float height, float x0, float y0, float x, float y, bool snap, float out[3], std::string& error);
// The degrees a rotate handle's drag from (x0, y0) to (x, y) turns about its axis, rounded to the rotate step when `snap`.
[[nodiscard]] bool gizmo_turn(Session& s, const GizmoFrame& f, GizmoHandle handle, float width, float height, float x0, float y0, float x, float y, bool snap, float& degrees, std::string& error);
// The handle under a viewport point: the active tool's first, then the nearest component handle; None beyond `tolerance` points.
[[nodiscard]] GizmoHandle gizmo_pick(Session& s, const GizmoFrame& f, float width, float height, float x, float y, float tolerance = kGizmoTolerance);
[[nodiscard]] bool drag_pending(Session& s);  // the last gizmo.drag with `live` stands on the bounds of a mesh still being read
void warm_surface(Session& s, float width, float height, float x, float y);  // starts reading the meshes under a viewport point while a move could snap
// With V held: the selection's vertex nearest to a viewport point or the one a drag holds, and the vertex it stands on or would go to.
struct VertexMarks { bool held = false, target = false; float at[3] = {0, 0, 0}, to[3] = {0, 0, 0}; };
[[nodiscard]] VertexMarks vertex_marks(Session& s, float width, float height, float x, float y, bool dragging);
// The gizmo over the viewport rect `r` (points); `hot` draws highlighted.
void paint_gizmo(Session& s, const GizmoFrame& f, ui::DrawList& out, const ui::Rect& r, GizmoHandle hot);
// A drag's entities moved into another document under the ids `ids` maps them to (a streamed world's re-home): the drag continues there.
void gizmo_document_moved(Session& s, const void* from, const void* to, const std::map<scene::LocalId, scene::LocalId>& ids);

}  // namespace jage::editor
