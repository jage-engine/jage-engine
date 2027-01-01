#pragma once
#include <array>

#include "jage/ui/canvas.hpp"

// 2D Scene view overlays kept in one unit so the gizmo path can move them cleanly.
namespace jage::editor {

class Session;

// Paints active 2D overlays over the Scene view canvas.
void paint_scene_2d_overlay(Session& s, ui::DrawList& out, const ui::Rect& view);

// Paints the 2D drop footprint for images dragged into the flat Scene view.
void paint_scene_2d_drop(Session& s, ui::DrawList& out, const ui::Rect& view, const std::array<float, 3>& at, const std::array<float, 2>& size);

}  // namespace jage::editor
