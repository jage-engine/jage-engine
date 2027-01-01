// The pressure curve of a tablet (pen.hpp).
#include <algorithm>
#include <cmath>

#include "jage/platform/pen.hpp"

namespace jage::platform {

// Fritsch and Butland, "A Method for Constructing Local Monotone Piecewise Cubic Interpolants", SIAM J. Sci. Stat. Comput. 5 (1984): between two points the curve never leaves their values.
float curved_pressure(std::span<const PressurePoint> curve, float raw) noexcept {
    raw = std::isfinite(raw) ? std::clamp(raw, 0.0f, 1.0f) : 0.0f;
    if (curve.empty()) return raw;
    if (raw <= curve.front().raw) return curve.front().curved;
    if (raw >= curve.back().raw) return curve.back().curved;
    std::size_t i = 1;
    while (curve[i].raw < raw) ++i;
    const auto slope = [&](std::size_t k) { return (curve[k].curved - curve[k - 1].curved) / (curve[k].raw - curve[k - 1].raw); };  // of the piece that ends in k
    const auto tangent = [&](std::size_t k) {
        if (k == 0) return slope(1);
        if (k + 1 == curve.size()) return slope(k);
        const float in = slope(k), out = slope(k + 1);
        if (in * out <= 0) return 0.0f;
        const float share = (1 + (curve[k + 1].raw - curve[k].raw) / (curve[k + 1].raw - curve[k - 1].raw)) / 3;
        return in * out / (share * out + (1 - share) * in);
    };
    const PressurePoint &a = curve[i - 1], &b = curve[i];
    const float h = b.raw - a.raw, t = (raw - a.raw) / h, t2 = t * t, t3 = t2 * t;
    const float v = (2 * t3 - 3 * t2 + 1) * a.curved + (t3 - 2 * t2 + t) * h * tangent(i - 1) + (3 * t2 - 2 * t3) * b.curved + (t3 - t2) * h * tangent(i);
    return std::clamp(v, 0.0f, 1.0f);
}

bool pressure_curve_fits(std::span<const PressurePoint> curve, std::string& why) {
    if (curve.empty()) return true;
    if (curve.size() == 1) { why = "a pressure curve has no points or at least two"; return false; }
    for (std::size_t i = 0; i < curve.size(); ++i) {
        const PressurePoint& p = curve[i];
        if (!(p.raw >= 0 && p.raw <= 1 && p.curved >= 0 && p.curved <= 1)) { why = "point " + std::to_string(i + 1) + " of the pressure curve lies outside 0 to 1"; return false; }
        if (i != 0 && !(p.raw > curve[i - 1].raw)) { why = "point " + std::to_string(i + 1) + " of the pressure curve does not lie right of the one before it"; return false; }
    }
    return true;
}

}  // namespace jage::platform
