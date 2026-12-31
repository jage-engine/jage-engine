// The ground patch: its component and the cuts it lies along (manual 42, "Ground patches").
#include <algorithm>
#include <cmath>

#include "detail.hpp"
#include "jage/spline/ground_patch.hpp"

using GroundPatch = jage::spline::GroundPatch;

JAGE_COMPONENT_IMPL(GroundPatch, 1) {
    b.client_chunk();
    b.doc("a height, a colour and a normal image laid on the terrain near the camera, along the entity's Spline or on a place: a trail with ruts, a dried puddle, roots (manual 42)");
    JAGE_FIELD(material).doc("a Lit material: its base map (the alpha covers with alpha clip on), normal map, metallic and smoothness, occlusion and height map");
    JAGE_FIELD(width).range(0, 512).doc("metres across; 0: the bed of the SplineCorridor on the same entity, 3 without one");
    JAGE_FIELD(length).range(0, 512).doc("metres along the entity's forward axis when it has no Spline; 0: as long as it is wide");
    JAGE_FIELD(repeat).min(0.1).doc("metres the images' height covers along the patch");
    JAGE_FIELD(depth).range(0, 1).doc("metres between the height map's black and white");
    JAGE_FIELD(level).range(0, 1).doc("the height map's value that lies on the terrain's own surface: lower values are pressed in, higher ones stand out");
    JAGE_FIELD(edge).min(0).doc("metres over which the patch joins the layers around it, by height");
    JAGE_FIELD(water).range(0, 1).doc("how full its low places stand with water in dry weather; rain fills them further");
    JAGE_FIELD(start).min(0).doc("start of the arc window in metres");
    JAGE_FIELD(end).min(0).doc("end of the arc window in metres; 0: the whole curve");
    JAGE_FIELD(order).doc("where patches overlap the one with the higher order lies on top");
}

namespace jage::spline {
using namespace detail;

std::vector<PatchCut> ground_patch_cuts(const Curve& curve, const GroundPatch& patch, const SplineCorridor* corridor, const SplineSweep* sweep, bool& closed) {
    std::vector<PatchCut> cuts;
    closed = false;
    const double from = std::max(static_cast<double>(patch.start), 0.0), to = patch.end > 0 ? std::min(static_cast<double>(patch.end), curve.length()) : curve.length();
    if (curve.empty() || !(to > from)) return cuts;
    closed = curve.closed() && from <= 0 && to >= curve.length();
    // the bed's width from the corridor's own samples, linear between them
    std::vector<CorridorSample> bed;
    if (!(patch.width > 0) && corridor != nullptr) bed = corridor_centreline(curve, *corridor, sweep);
    std::size_t at = 0;
    const auto width = [&](double distance) {
        if (patch.width > 0) return static_cast<double>(patch.width);
        if (bed.empty()) return 3.0;
        while (at + 1 < bed.size() && bed[at + 1].distance < distance) ++at;
        const CorridorSample &a = bed[at], &b = bed[std::min(at + 1, bed.size() - 1)];
        const double wa = a.section.width >= 0 ? a.section.width : static_cast<double>(corridor->width), wb = b.section.width >= 0 ? b.section.width : static_cast<double>(corridor->width);
        const double t = b.distance > a.distance ? std::clamp((distance - a.distance) / (b.distance - a.distance), 0.0, 1.0) : 0.0;
        return wa + (wb - wa) * t;
    };
    constexpr double kStep = 0.5, kFine = 0.0125;
    constexpr std::size_t kMost = 8192;
    const auto cut = [&](double distance) {
        const Curve::Sample s = curve.evaluate(distance);
        const double l = std::sqrt(s.tangent.x * s.tangent.x + s.tangent.z * s.tangent.z), half = 0.5 * std::max(width(distance), 0.05);
        const Vec3d across = l > 1e-9 ? Vec3d{-s.tangent.z / l * half, 0, s.tangent.x / l * half} : Vec3d{half, 0, 0};
        cuts.push_back({s.position, across, distance - from});
    };
    const double step = std::max(kStep, (to - from) / static_cast<double>(kMost));
    cut(from);
    for (double d = from; d < to && cuts.size() < kMost * 4;) {
        // closer where the way turns by more than about three degrees a step
        double next = std::min(d + step, to);
        const Vec3d a = curve.evaluate(d).tangent;
        while (next - d > kFine) {
            const Vec3d b = curve.evaluate(next).tangent;
            if (a.x * b.x + a.y * b.y + a.z * b.z > 0.9985) break;
            next = d + (next - d) * 0.5;
        }
        cut(next);
        d = next;
    }
    return cuts;
}

}  // namespace jage::spline
