#pragma once
#include <cmath>

namespace jage::renderer {

// What a picture was metered at and the place of its camera, in metres of the world (manual 15, "Auto exposure").
struct MeteredExposure {
    double ev100 = 0;
    double position[3] = {0, 0, 0};
    float forward[3] = {0, 0, 0};
    bool valid = false;
    bool operator==(const MeteredExposure&) const = default;
};

// Within 5 cm and one degree: the picture taken there is the same one.
[[nodiscard]] inline bool same_place(const MeteredExposure& a, const MeteredExposure& b) noexcept {
    double way = 0, along = 0, aa = 0, bb = 0;
    for (int i = 0; i < 3; ++i) {
        const double d = a.position[i] - b.position[i], fa = static_cast<double>(a.forward[i]), fb = static_cast<double>(b.forward[i]);
        way += d * d;
        along += fa * fb;
        aa += fa * fa;
        bb += fb * fb;
    }
    return way < 0.05 * 0.05 && along > 0.99985 * std::sqrt(aa * bb);
}

}  // namespace jage::renderer
