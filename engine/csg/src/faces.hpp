#pragma once
// Where a picture lies on a face (manual 34, "Pictures on faces"): the axes as one looks at it and the corner it starts from.
#include <cmath>

#include "jage/csg/csg.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::csg::detail {

struct FaceAxes { Vec3d right, up; };

// The dominant axis of the normal picks the plane; right, up and the normal are right-handed, so a picture reads from left to right.
[[nodiscard]] inline FaceAxes face_axes(const Vec3d& n) noexcept {
    const double ax = std::fabs(n.x), ay = std::fabs(n.y), az = std::fabs(n.z);
    if (ax >= ay && ax >= az) return {{0, 0, n.x > 0 ? -1.0 : 1.0}, {0, 1, 0}};
    if (ay >= az) return {{1, 0, 0}, {0, 0, n.y > 0 ? -1.0 : 1.0}};
    return {{n.z > 0 ? 1.0 : -1.0, 0, 0}, {0, 1, 0}};
}

// Metres of p along `axis`, which is a coordinate axis or its opposite, from the side of the box it points away from.
[[nodiscard]] inline double from_side(const Bounds& box, const Vec3d& axis, const Vec3d& p) noexcept {
    const auto part = [](double a, double low, double high, double at) { return a > 0 ? at - low : a < 0 ? high - at : 0.0; };
    return part(axis.x, box.min.x, box.max.x, p.x) + part(axis.y, box.min.y, box.max.y, p.y) + part(axis.z, box.min.z, box.max.z, p.z);
}

}  // namespace jage::csg::detail

JAGE_FP_STRICT_END
