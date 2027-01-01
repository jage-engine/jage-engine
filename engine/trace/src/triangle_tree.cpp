// The triangles of one mesh and the questions a ray asks of them.
// source: own, manual 62 "The tree"
#include "jage/trace/triangle_tree.hpp"

#include "triangle_walk.hpp"

namespace jage::trace {

void TriangleTree::build() {
    std::vector<Box> boxes(triangles_.size());
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        boxes[i] = {triangles_[i][0], triangles_[i][0]};
        for (const auto& p : triangles_[i]) for (std::size_t c = 0; c < 3; ++c) { boxes[i].lo[c] = std::min(boxes[i].lo[c], p[c]); boxes[i].hi[c] = std::max(boxes[i].hi[c], p[c]); }
    }
    tree_.build(boxes, 4);
    std::vector<Corners> sorted(triangles_.size());
    for (std::size_t i = 0; i < sorted.size(); ++i) sorted[i] = triangles_[tree_.order()[i]];
    triangles_ = std::move(sorted);
}

bool TriangleTree::nearest(Vec3 o, Vec3 d, Met& best) const {
    bool any = false;
    each_hit(o, d, best.t, [&](const Met& m, const Corners&) {
        if (m.t < best.t || (any && m.triangle < best.triangle)) { best = m; any = true; }
        return false;
    });
    return any;
}

bool TriangleTree::hit(Vec3 o, Vec3 d, double& best, Vec3& normal) const {
    bool any = false;
    std::uint32_t at = 0;
    each_hit(o, d, best, [&](const Met& m, const Corners& t) {
        if (!(m.t < best || (any && m.triangle < at))) return false;
        best = m.t;
        at = m.triangle;
        normal = cross(wide(t[1]) - wide(t[0]), wide(t[2]) - wide(t[0]));
        any = true;
        return false;
    });
    return any;
}

bool TriangleTree::any(Vec3 o, Vec3 d, double reach) const {
    bool met = false;
    each_hit(o, d, reach, [&](const Met& m, const Corners&) { return met = m.t < reach; });
    return met;
}

}  // namespace jage::trace
