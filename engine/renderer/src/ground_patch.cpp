// source: own, manual 42 "Ground patches"
#include "jage/renderer/ground_patch.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace jage::renderer {

bool GroundPatchCut::operator==(const GroundPatchCut& o) const noexcept {
    return middle.x == o.middle.x && middle.y == o.middle.y && middle.z == o.middle.z && side.x == o.side.x && side.y == o.side.y && along == o.along;
}
bool GroundPatchDraw::operator==(const GroundPatchDraw& o) const noexcept {
    return entity == o.entity && material == o.material && repeat == o.repeat && depth == o.depth && level == o.level && edge == o.edge && water == o.water && ends == o.ends && cuts == o.cuts;
}

std::vector<GroundPatchCut> ground_patch_cuts(std::span<const schema::Vec3d> way, float width) {
    std::vector<GroundPatchCut> cuts;
    if (way.size() < 2) return cuts;
    float along = 0;
    for (std::size_t k = 0; k < way.size(); ++k) {
        const schema::Vec3d& before = way[k == 0 ? 0 : k - 1];
        const schema::Vec3d& after = way[std::min(k + 1, way.size() - 1)];
        const auto unit = [](double x, double z) { const double l = std::hypot(x, z); return l > 1e-9 ? std::array<double, 2>{x / l, z / l} : std::array<double, 2>{0, 0}; };
        const std::array<double, 2> a = unit(way[k].x - before.x, way[k].z - before.z), b = unit(after.x - way[k].x, after.z - way[k].z);
        const std::array<double, 2> t = unit(a[0] + b[0], a[1] + b[1]);
        // the cut through a bend is as much longer as the strip keeps its width beside it
        const std::array<double, 2>& leg = k == 0 ? b : a;
        const double half = static_cast<double>(width) * 0.5 / std::max(t[0] * leg[0] + t[1] * leg[1], 0.5);
        if (k != 0) along += static_cast<float>(std::hypot(way[k].x - before.x, way[k].z - before.z));
        cuts.push_back({way[k], {static_cast<float>(-t[1] * half), static_cast<float>(t[0] * half)}, along});
    }
    return cuts;
}

}  // namespace jage::renderer
