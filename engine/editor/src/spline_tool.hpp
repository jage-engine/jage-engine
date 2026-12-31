#pragma once
#include <cstddef>
#include <vector>

#include "jage/spline/spline.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

// The Scene view's spline tool (manual 14, "Spline tool"; manual 36, "Editor"): the primary's control points picked, moved, inserted
// and removed by mouse, its widths dragged across the curve; every edit runs a spline.* command and is one undo step.
namespace jage::editor {

void edit_lake_ring(Session& s, scene::LocalId id, std::size_t ring);
bool lake_control_points(Session& s, const scene::Entity& e, spline::Spline& points, std::size_t& ring);

struct SplineToolHit {
    enum class Kind : std::uint8_t { None, Gizmo, Width, Point, Curve, Bed, Depth, Bank };  // Bed, Depth and Bank: the corridor's at a point
    Kind kind = Kind::None;
    std::size_t index = 0;  // the point, or the point whose width handle
    int side = 1;           // a width handle: 1 right of the curve, -1 left
    double distance = 0;    // on the curve: metres along it in the entity's space
    GizmoHandle handle = GizmoHandle::None;
    friend bool operator==(const SplineToolHit&, const SplineToolHit&) = default;
};

[[nodiscard]] bool spline_tool_active(Session& s);                       // the spline tool is chosen and the primary has a Spline
[[nodiscard]] std::vector<std::size_t> spline_tool_points(Session& s);  // the primary's selected control points, ascending
[[nodiscard]] bool spline_tool_ground(Session& s);                      // moved points follow the surface below them
[[nodiscard]] bool spline_tool_dragging(Session& s);
// What the tool's bar shows: the point count, the spline's tension and the first selected point's width and roll (with a sweep).
struct SplineToolValues { std::size_t points = 0; bool sweep = false; double tension = 0.5, width = 0, roll = 0; bool corridor = false, carves = false, drop = false; double bed = 0, depth = 0, bank = 0, bowl = 0; };
[[nodiscard]] bool spline_tool_values(Session& s, SplineToolValues& out);
// What lies under a viewport point (points from the viewport's top left): the move gizmo, a width handle, a control point, the curve.
[[nodiscard]] SplineToolHit spline_tool_hit(Session& s, float width, float height, float x, float y);
// A pointer event at a viewport point; true when the tool took it.
bool spline_tool_pointer(Session& s, const ui::PointerEventRef& ev, float x, float y, float width, float height);
[[nodiscard]] bool spline_tool_pointer_over(Session& s);  // the pointer's last event was over the Scene canvas
// Delete and Backspace remove the selected points, End sets them onto the ground, Escape ends a drag as it began or clears the points.
bool spline_tool_key(Session& s, platform::Key key);
// The selected points removed, or set onto the ground; with a SplineCorridor the terrain follows in the same undo step.
bool spline_tool_remove(Session& s);
bool spline_tool_drop(Session& s);
[[nodiscard]] double spline_tool_corridor_ms(Session& s);  // the last edit's corridor on the terrain in ms, -1 without one
// The tool over the viewport rect `r`: the selected points, their tangents and width handles, the gizmo and the point the curve would take.
void paint_spline_tool(Session& s, ui::DrawList& out, const ui::Rect& r);

}  // namespace jage::editor
