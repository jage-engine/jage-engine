#pragma once

#include <algorithm>
#include <span>

#include "jage/assets/vector.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::ui::detail {

// A shape of points in the unit square, stroked with round ends in the middle of `r`; `stroke` is a share of its side.
inline void draw_sign(DrawList& out, const Rect& r, std::span<const float> points, float stroke, const Color& color) {
    const float s = std::min(r.width, r.height), x = r.x + (r.width - s) / 2, y = r.y + (r.height - s) / 2;
    if (s <= 0) return;
    assets::VecPathBuilder path;
    path.set_tolerance(out.vector_tolerance());
    for (std::size_t i = 0; i + 1 < points.size(); i += 2) {
        if (i == 0) path.move_to(x + s * points[i], y + s * points[i + 1]);
        else path.line_to(x + s * points[i], y + s * points[i + 1]);
    }
    assets::VecStrokeStyle style;
    style.width = std::max(1.0f, s * stroke);
    style.join = assets::VecJoin::Round;
    style.cap = assets::VecCap::Round;
    (void)out.stroke_path(path.contours(), style, color);
}

inline constexpr float kTick[] = {0.22f, 0.53f, 0.42f, 0.72f, 0.78f, 0.30f};
inline constexpr float kDash[] = {0.27f, 0.5f, 0.73f, 0.5f};

}  // namespace jage::ui::detail
