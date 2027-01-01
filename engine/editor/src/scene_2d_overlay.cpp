#include "scene_2d_overlay.hpp"

#include <array>
#include <vector>

#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"

namespace jage::editor {

void paint_scene_2d_overlay(Session& s, ui::DrawList&, const ui::Rect&) {
    if (!s.camera.mode_2d || !s.overlays) return;
}

void paint_scene_2d_drop(Session& s, ui::DrawList& out, const ui::Rect& view, const std::array<float, 3>& at, const std::array<float, 2>& size) {
    const float hw = size[0] > 0.0f ? size[0] * 0.5f : 0.5f;
    const float hh = size[1] > 0.0f ? size[1] * 0.5f : 0.5f;
    const std::array<std::array<float, 3>, 4> corners{{
        {at[0] - hw, at[1] - hh, at[2]},
        {at[0] + hw, at[1] - hh, at[2]},
        {at[0] + hw, at[1] + hh, at[2]},
        {at[0] - hw, at[1] + hh, at[2]},
    }};
    std::vector<float> pts;
    pts.reserve(8);
    for (const auto& c : corners) {
        float sx = 0, sy = 0, depth = 0;
        if (!world_to_view(s.camera, view.width, view.height, c.data(), sx, sy, depth)) return;
        pts.push_back(view.x + sx);
        pts.push_back(view.y + sy);
    }
    const ui::Color accent = ui::Color::rgba(0.30f, 0.62f, 1.0f, 0.95f);
    out.polyline(pts, 2.0f, accent, true);
}

}  // namespace jage::editor
