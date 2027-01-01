#pragma once
#include <cstdint>

#include "jage/trace/triangle_tree.hpp"

// The triangles of a mesh as a pointer asks them (manual 14, "Snapping").
namespace jage::editor {

using D3 = trace::Vec3;
using trace::Corners;
using trace::cross;
using trace::dot;
using trace::wide;

// What a ray met: the plane's normal, not unit, and how the place divides the triangle among its second and third corner.
struct Met {
    D3 normal{0, 1, 0};
    std::uint32_t part = 0, source = 0;  // `source`: the triangle's place in the part's index list, in triangles
    double u = 0, v = 0;
};

// The triangles of one part. Each takes its place, also one whose corners are not there (`nothing`), so its number is that of the index list.
struct TriangleTree : trace::TriangleTree {
    std::uint32_t part = 0;  // of its mesh: a renderer draws it in the material of this number
    void nothing(const std::array<float, 3>& at) { add({at, at, at}); }
    // The nearest triangle with 0 <= t < `best`.
    [[nodiscard]] bool hit(D3 o, D3 d, double& best, Met& met) const {
        trace::Met at;
        at.t = best;
        D3 normal;
        if (!nearest(o, d, at, normal)) return false;
        best = at.t;
        met = {normal, part, at.triangle, at.u, at.v};
        return true;
    }
};

}  // namespace jage::editor
