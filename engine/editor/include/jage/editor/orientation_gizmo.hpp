#pragma once

// Top-right Scene view orientation gizmo: click an axis handle for that view, centre toggles perspective and ortho.
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/editor/session.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::editor {

enum class OrientationHit : std::uint8_t {
    None,
    PosX,
    NegX,
    PosY,
    NegY,
    PosZ,
    NegZ,
    Center,
};

struct OrientationGizmoGeometry {
    float cx = 0;
    float cy = 0;
    float radius = 0;
    bool visible = false;
};

[[nodiscard]] OrientationGizmoGeometry orientation_gizmo_geometry(const ui::Rect& canvas) noexcept;
[[nodiscard]] OrientationHit orientation_gizmo_hit(const Camera& cam, const ui::Rect& canvas, float x, float y) noexcept;
[[nodiscard]] bool orientation_gizmo_handle_point(const Camera& cam, const ui::Rect& canvas, OrientationHit target, float& x, float& y) noexcept;
[[nodiscard]] std::string_view orientation_hit_axis_name(OrientationHit hit) noexcept;
[[nodiscard]] std::string orientation_gizmo_label(const Camera& cam);
void paint_orientation_gizmo(const Camera& cam, const ui::Rect& canvas, ui::DrawList& out, OrientationHit hot);

}  // namespace jage::editor
