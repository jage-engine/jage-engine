#pragma once
#include <algorithm>
#include <cmath>
#include <compare>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/core/saturate.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {

// Raster steps from the area's origin: x east, y north.
struct Pt {
    std::int32_t x = 0, y = 0;
    friend auto operator<=>(const Pt&, const Pt&) = default;
};

// The same frame in metres.
struct V2 {
    double x = 0, y = 0;
};
[[nodiscard]] inline V2 operator+(V2 a, V2 b) noexcept { return {a.x + b.x, a.y + b.y}; }
[[nodiscard]] inline V2 operator-(V2 a, V2 b) noexcept { return {a.x - b.x, a.y - b.y}; }
[[nodiscard]] inline V2 operator*(V2 a, double k) noexcept { return {a.x * k, a.y * k}; }
[[nodiscard]] inline double dot(V2 a, V2 b) noexcept { return a.x * b.x + a.y * b.y; }
[[nodiscard]] inline double cross(V2 a, V2 b) noexcept { return a.x * b.y - a.y * b.x; }
[[nodiscard]] inline double length(V2 a) noexcept { return std::sqrt(dot(a, a)); }
[[nodiscard]] inline V2 left_of(V2 a) noexcept { return {-a.y, a.x}; }
[[nodiscard]] inline V2 right_of(V2 a) noexcept { return {a.y, -a.x}; }
[[nodiscard]] inline V2 unit(V2 a) noexcept {
    const double l = length(a);
    return l > 0 ? V2{a.x / l, a.y / l} : V2{1, 0};
}

inline constexpr double kSteps = 1024.0, kStep = 1.0 / 1024.0;
[[nodiscard]] inline Pt to_pt(V2 v) noexcept {
    return {core::saturate_cast<std::int32_t>(std::floor(v.x * kSteps + 0.5)), core::saturate_cast<std::int32_t>(std::floor(v.y * kSteps + 0.5))};
}
[[nodiscard]] inline V2 to_v(Pt p) noexcept { return {static_cast<double>(p.x) * kStep, static_cast<double>(p.y) * kStep}; }
// Twice the signed area of a, b, c; positive when they turn left.
[[nodiscard]] inline std::int64_t turn(Pt a, Pt b, Pt c) noexcept {
    return (std::int64_t{b.x} - a.x) * (std::int64_t{c.y} - a.y) - (std::int64_t{b.y} - a.y) * (std::int64_t{c.x} - a.x);
}
[[nodiscard]] inline std::uint64_t pack(Pt p) noexcept {
    return (std::uint64_t{static_cast<std::uint32_t>(p.x)} << 32) | static_cast<std::uint32_t>(p.y);
}

// Closed; what they enclose lies on their left, so a hole turns right.
using Ring = std::vector<Pt>;
using Rings = std::vector<Ring>;
using Edge = std::pair<Pt, Pt>;

enum class Op : std::uint8_t { unite, positive, subtract };
// Clipper2 on the raster; `out` comes back canonical. False when the library refuses.
[[nodiscard]] bool clip(Op op, const Rings& a, const Rings& b, Rings& out);

// Edges that run both ways cancel, and rings are traced again in one order for one region.
void canonical(Rings& rings);
[[nodiscard]] Rings trace(std::vector<Edge> edges);
[[nodiscard]] std::vector<Edge> sorted_edges(const Rings& rings);
[[nodiscard]] inline bool has_edge(const std::vector<Edge>& edges, Pt a, Pt b) noexcept {
    return std::binary_search(edges.begin(), edges.end(), Edge{a, b});
}
[[nodiscard]] double ring_area(const Ring& ring) noexcept;
[[nodiscard]] bool inside(const Ring& ring, Pt p) noexcept;
[[nodiscard]] bool inside(const Rings& rings, Pt p) noexcept;

// The angle a chord spans when it stays within 4 mm of a circle.
[[nodiscard]] double arc_step(double radius) noexcept;
// Points of an arc round `centre` from `from` over `sweep` radians, the radius running from r0 to r1.
void arc(V2 centre, V2 from, double r0, double r1, double sweep, std::vector<V2>& out);
[[nodiscard]] Ring circle(V2 centre, double radius);
// A convex outline grown by `by` with round corners.
[[nodiscard]] Ring grown_convex(std::span<const V2> outline, double by);
[[nodiscard]] Ring hull(std::vector<Pt> points);

[[nodiscard]] bool grow(const Rings& in, double by, Rings& out);
// Fills exterior places narrower than 2r, or removes interior ones; pieces up to `least` square metres stay as they are.
[[nodiscard]] bool close_narrow(Rings& rings, double r, double least);
[[nodiscard]] bool open_narrow(Rings& rings, double r, double least);
// Takes out points where a ring runs out and back within three steps.
void drop_spikes(Rings& rings);
// Keeps the greatest outer ring with its holes; the outer rings left out go to `cut`.
void keep_greatest(Rings& rings, Rings* cut);

[[nodiscard]] double distance(V2 p, V2 a, V2 b, double* along = nullptr) noexcept;

// The greatest distance of a point of `rings` from the lines of `from`, no more than `most`.
[[nodiscard]] double farthest(const Rings& rings, const Rings& from, double most);

class SegmentGrid {
public:
    struct Segment {
        Pt a, b;
        std::uint32_t ring = 0, index = 0;
    };
    explicit SegmentGrid(const Rings& rings);
    explicit SegmentGrid(const std::vector<Edge>& edges);
    [[nodiscard]] const std::vector<Segment>& segments() const noexcept { return segments_; }
    // Visits every segment whose cells touch the box; a segment may come more than once.
    template <typename F> void near(V2 p, double r, F&& visit) const {
        if (segments_.empty()) return;
        const std::int32_t x0 = column(p.x - r), x1 = column(p.x + r), y0 = row(p.y - r), y1 = row(p.y + r);
        for (std::int32_t y = y0; y <= y1; ++y)
            for (std::int32_t x = x0; x <= x1; ++x) {
                const std::size_t cell = static_cast<std::size_t>(y) * static_cast<std::size_t>(columns_) + static_cast<std::size_t>(x);
                for (std::uint32_t i = starts_[cell]; i < starts_[cell + 1]; ++i) visit(segments_[items_[i]]);
            }
    }

private:
    void sort_in();
    [[nodiscard]] std::int32_t column(double x) const noexcept { return std::clamp(core::saturate_cast<std::int32_t>(std::floor((x - low_.x) / cell_)), 0, columns_ - 1); }
    [[nodiscard]] std::int32_t row(double y) const noexcept { return std::clamp(core::saturate_cast<std::int32_t>(std::floor((y - low_.y) / cell_)), 0, rows_ - 1); }
    std::vector<Segment> segments_;
    std::vector<std::uint32_t> starts_, items_;
    V2 low_;
    double cell_ = 2;
    std::int32_t columns_ = 1, rows_ = 1;
};

// Points of `rings` within so many steps of a point of `to` move onto it.
void snap_points(Rings& rings, const Rings& to, double within);
// Two rings share a line although their points differ by the raster's rounding: `rings` takes the points of `from` on its edges.
void take_points(Rings& rings, const Rings& from, double within);

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
