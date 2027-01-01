#pragma once
#include "rail_detail.hpp"
#include "jage/roads/rail_mesh.hpp"
#include "jage/core/saturate.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::rail {
using Mat = RailMaterial;
using Colour = std::uint32_t;
constexpr Colour steel = 0xff696a6b, bright = 0xff97958e, rust = 0xff0c101c, dark = 0xff100f0e;
constexpr Colour cement = 0xff817c75, gravel = 0xff363b42, yellow = 0xff0f629d, red = 0xff030775;
constexpr Colour white = 0xff696e70, blue = 0xff906022;
constexpr double cell_size = 128;

inline RailCell cell(RailPoint point) {
    return {core::saturate_cast<int>(std::floor(point.x/cell_size)),core::saturate_cast<int>(std::floor(point.z/cell_size))};
}
inline RailFrame shifted(RailFrame f, double x, double y = 0, double z = 0) {
    f.centre = f.point(x,y,z);
    return f;
}
struct Painter {
    RailChunk& chunk;
    void quad(Mat mat, Colour colour, RailPoint a, RailPoint b, RailPoint c, RailPoint d);
    void box(Mat mat, Colour colour, RailFrame f, double width, double height, double depth);
    void beam(Mat mat, Colour colour, RailPoint a, RailPoint b, double width, double height);
    void strip(Mat mat, Colour colour, RailFrame a, RailFrame b, double x, double y, double u, double v);
    void section(RailFrame a, RailFrame b, double start, double end, double toe = 1, double heel = 1);
    void bed(const RailFrame& a, const RailFrame& b, double x, double y, double head,
             double right, double left, double right_end, double left_end, RailPoint eye, double pitch);
    void mast(RailFrame row, int side);
    void platform(RailFrame a, RailFrame b, double x, double height, int side, bool first, bool last, bool close);
    void buffer(RailFrame row, bool from);
    void barrier(const RailSignal& signal, double width);
};
}  // namespace jage::roads::rail
JAGE_FP_STRICT_END
