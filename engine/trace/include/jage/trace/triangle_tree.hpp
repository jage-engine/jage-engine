#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/trace/box_tree.hpp"
#include "jage/trace/vector.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::trace {

// Where a ray meets a triangle: the place is corner 0 + u (corner 1 - corner 0) + v (corner 2 - corner 0).
struct Met {
    double t = 0, u = 0, v = 0;
    std::uint32_t triangle = 0;  // its number in the order of add()
    bool front = true;           // the side its corners run counter-clockwise on
};

// The triangles of one mesh. Two that share an edge leave no gap between them; of two hits at one distance the lower number counts.
class TriangleTree {
public:
    void reserve(std::size_t triangles) { triangles_.reserve(triangles); }
    void add(const Corners& t) { triangles_.push_back(t); }
    void build();  // after the last add(), before the first question
    // The same tree over triangles that moved, for a mesh its bones pose: `move(number, corners)` for each, by its number in the order of add().
    template <typename Move>
    void refit(const Move& move) {
        for (std::size_t i = 0; i < triangles_.size(); ++i) move(tree_.order()[i], triangles_[i]);
        refit();
    }
    [[nodiscard]] std::size_t count() const noexcept { return triangles_.size(); }
    [[nodiscard]] const Box& bounds() const noexcept { return tree_.bounds(); }
    [[nodiscard]] std::size_t bytes() const noexcept { return tree_.bytes() + triangles_.capacity() * sizeof(Corners); }

    // The nearest triangle with 0 <= t < best.t; `d` has any length, and t counts in it.
    [[nodiscard]] bool nearest(Vec3 o, Vec3 d, Met& best) const;
    // The same with the plane's normal, not unit, and for a caller that wants the plane alone.
    [[nodiscard]] bool nearest(Vec3 o, Vec3 d, Met& best, Vec3& normal) const;
    [[nodiscard]] bool hit(Vec3 o, Vec3 d, double& best, Vec3& normal) const;
    [[nodiscard]] bool any(Vec3 o, Vec3 d, double reach) const;  // one with 0 <= t < reach
    // Calls `take(met, normal)` for triangles with 0 <= t <= best, in no order; it may lower `best` and ends the walk with true.
    template <typename Take> void each_hit(Vec3 o, Vec3 d, const double& best, const Take& take) const;

    // Calls `take` with every corner of the triangles whose boxes come within `spread` of the ray per unit of its length.
    template <typename Take>
    void corners_near(Vec3 o, Vec3 d, double spread, const Take& take, bool cylinder = false) const {
        tree_.visit([&](std::array<float, 3> lo, std::array<float, 3> hi) {
            Vec3 far;
            far.x = std::max(std::fabs(static_cast<double>(lo[0]) - o.x), std::fabs(static_cast<double>(hi[0]) - o.x));
            far.y = std::max(std::fabs(static_cast<double>(lo[1]) - o.y), std::fabs(static_cast<double>(hi[1]) - o.y));
            far.z = std::max(std::fabs(static_cast<double>(lo[2]) - o.z), std::fabs(static_cast<double>(hi[2]) - o.z));
            return meets(lo, hi, cylinder ? spread : spread * std::sqrt(dot(far, far)), o, d);
        }, [&](std::uint32_t first, std::uint32_t count) {
            for (std::uint32_t i = first; i < first + count; ++i) for (const auto& p : triangles_[i]) take(wide(p));
        });
    }
    // Calls `take` with every triangle in a leaf whose box meets lo..hi.
    template <typename Take>
    void in_box(const std::array<float, 3>& lo, const std::array<float, 3>& hi, const Take& take) const {
        tree_.visit([&](const std::array<float, 3>& a, const std::array<float, 3>& b) {
            return a[0] <= hi[0] && b[0] >= lo[0] && a[1] <= hi[1] && b[1] >= lo[1] && a[2] <= hi[2] && b[2] >= lo[2];
        }, [&](std::uint32_t first, std::uint32_t count) {
            for (std::uint32_t i = first; i < first + count; ++i) take(triangles_[i]);
        });
    }

private:
    // the box, `grow` wider on every side, and the ray from 0 on
    static bool meets(const std::array<float, 3>& lo, const std::array<float, 3>& hi, double grow, Vec3 o, Vec3 d) noexcept {
        double t0 = 0, t1 = std::numeric_limits<double>::infinity();
        const std::array<double, 3> from{o.x, o.y, o.z}, dir{d.x, d.y, d.z};
        for (std::size_t c = 0; c < 3; ++c) {
            const double l = static_cast<double>(lo[c]) - grow, h = static_cast<double>(hi[c]) + grow;
            if (dir[c] == 0) { if (from[c] < l || from[c] > h) return false; continue; }
            const double a = (l - from[c]) / dir[c], b = (h - from[c]) / dir[c];
            t0 = std::max(t0, std::min(a, b));
            t1 = std::min(t1, std::max(a, b));
            if (t0 > t1) return false;
        }
        return true;
    }
    [[nodiscard]] std::vector<Box> boxes() const;
    void refit();
    BoxTree tree_;
    std::vector<Corners> triangles_;  // leaf by leaf; tree_.order() has their numbers
};

}  // namespace jage::trace

JAGE_FP_STRICT_END
