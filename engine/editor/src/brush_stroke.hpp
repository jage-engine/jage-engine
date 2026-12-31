#pragma once
#include <vector>

#include "jage/editor/scene_ray.hpp"
#include "jage/editor/session.hpp"
#include "jage/schema/types.hpp"
#include "jage/ui/canvas.hpp"

// What the brushes over the drawn surfaces share (manual 14, "Scene tools", "Paint Objects"): a drag's steps, the points a stroke keeps, the ring.
namespace jage::editor {

// How many steps a drag of dx, dy points takes: a fifth of the brush on the screen each, so a quick one leaves no gap and a slow one asks little.
[[nodiscard]] int stroke_steps(const Camera& camera, const SurfaceHit* under, float radius, float width, float height, float dx, float dy) noexcept;

// The points of a stroke: a quarter of the radius apart, a straight run by its ends alone.
class StrokeRun {
public:
    enum class Step : std::uint8_t { None, Starts, Adds, Replaces };  // Replaces: the stroke's last point; Starts: past an edge a stroke of its own
    [[nodiscard]] Step next(const schema::Vec3& position, const schema::Vec3& normal, float radius);
    void clear() { since_.clear(); tip_ = false; }

private:
    struct Point { schema::Vec3 position, normal; };
    std::vector<Point> since_;  // from the last point that stays on
    bool tip_ = false;          // a point after it, which a straight run still moves
};

void paint_brush_ring(Session& s, ui::DrawList& out, const ui::Rect& r, const schema::Vec3& centre, const schema::Vec3& normal, float radius, const ui::Color& colour);

}  // namespace jage::editor
