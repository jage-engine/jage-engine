#pragma once
#include <cstdint>
#include <span>
#include <string>

#include "jage/core/vec3d.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/session.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

// Handles a tool draws over the Scene view (manual 14, "Scene handles"): hit by screen size, dragged on what they were grabbed on, painted.
// The owner makes them every frame, gives their values a meaning and runs its own command; one drag is the owner's one undo step.
namespace jage::editor {

struct SceneHandle {
    enum class Kind : std::uint8_t { Point, Axis, Direction };  // free in the view's plane; metres from `origin` along `axis`; turned about `origin`
    std::uint32_t id = 0;       // the owner's; at most one handle of a list has it
    Kind kind = Kind::Point;
    core::Vec3d position{};     // in the world, where it is drawn and hit
    core::Vec3d origin{};       // Axis and Direction
    core::Vec3d axis{};         // Axis: of length 1
    ui::Color colour{};
};
struct SceneHandleDrag {
    core::Vec3d position{};     // Point: where it is now; Axis and Direction: on the line or the sphere
    double value = 0;           // Axis: metres along it, negative on the other side of the origin
    core::Vec3d direction{};    // Direction: of length 1
};

inline constexpr float kSceneHandlePoints = 7;  // a handle is hit this close, in viewport points

// The nearest handle within reach of a viewport point, -1 without one; `distance` (in viewport points) receives how far it is.
[[nodiscard]] int scene_handle_hit(const Session& s, std::span<const SceneHandle> handles, float width, float height, float x, float y, float* distance = nullptr);
// The pointer at (x, y) for a handle as it was at the press; false with a reason where the view gives no answer (it looks along the axis).
[[nodiscard]] bool scene_handle_drag(const Session& s, const SceneHandle& grabbed, float width, float height, float x, float y, SceneHandleDrag& out, std::string& error);
// `hot` and `grabbed` are ids, -1 for none.
void paint_scene_handles(const Session& s, std::span<const SceneHandle> handles, std::int64_t hot, std::int64_t grabbed, ui::DrawList& out, const ui::Rect& r);

}  // namespace jage::editor
