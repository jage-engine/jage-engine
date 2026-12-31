// The check of a directional fill under the main light's shadow that the decal, far-field proxy and impostor cases share (manual 15).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <vector>

namespace jage::renderer::fill_test {

// RGBA frames of the same view at the same sample count. Report both values at the largest RGB error.
template<class T>
double shadow_difference(const char* label, std::size_t width, const std::vector<T>& searched, const std::vector<T>& resolved) {
    if (width == 0 || searched.empty() || searched.size() != resolved.size() || searched.size() % (4 * width) != 0) return std::numeric_limits<double>::infinity();
    std::size_t at = 0;
    double worst = 0, sum = 0;
    for (std::size_t i = 0; i < searched.size(); ++i) {
        if (i % 4 == 3) continue;
        const double delta = std::fabs(static_cast<double>(searched[i]) - static_cast<double>(resolved[i]));
        if (!std::isfinite(delta)) return std::numeric_limits<double>::infinity();
        if (delta > worst) { at = i; worst = delta; }
        sum += delta;
    }
    std::printf("    %s: largest %.7f at (%zu,%zu) channel %zu, first %.7f second %.7f, mean %.7f\n", label, worst, at / 4 % width, at / 4 / width, at % 4,
                static_cast<double>(searched[at]), static_cast<double>(resolved[at]), sum / static_cast<double>(searched.size() / 4 * 3));
    return worst;
}

// Float RGBA frames of one view without ambient light: what a pixel holds is the sum of the two lights' direct light.
struct Frames {
    std::vector<float> dark;        // both lights black
    std::vector<float> unshadowed;  // the sun alone, casting nothing
    std::vector<float> sun;         // the sun alone with its shadow
    std::vector<float> fill_free;   // the sun and the fill, the option off
    std::vector<float> fill_main;   // the sun and the fill, the option on
};
// the least light of a measured pixel, far above a 16 bit float's steps near black
inline constexpr float kLeastLight = 1e-3f;
struct Counts {
    std::size_t masked = 0, measured = 0, shadowed = 0, lit = 0, off = 0;  // measured: lit by both lights without the shadow
    float worst = 0;  // the largest error, as a share of the fill's light
    [[nodiscard]] bool holds(std::size_t least) const noexcept { return shadowed >= least && lit >= least && off * 100 <= measured; }
    void print(const char* what) const {
        std::printf("    %s: %zu pixels, %zu lit by both lights, of them %zu in the sun's shadow, %zu outside it, %zu off the sun's factor (worst %.3f)\n", what, masked, measured, shadowed, lit, off, static_cast<double>(worst));
    }
};
inline float rgb(const std::vector<float>& frame, std::size_t pixel) { return frame[pixel * 4] + frame[pixel * 4 + 1] + frame[pixel * 4 + 2]; }

// over the pixels of `mask`: the fill's light with the option is its light without it times the sun's shadow factor
inline Counts count(const Frames& f, const std::vector<bool>& mask) {
    Counts c;
    const std::size_t n = mask.size();
    if (f.dark.size() != n * 4 || f.unshadowed.size() != n * 4 || f.sun.size() != n * 4 || f.fill_free.size() != n * 4 || f.fill_main.size() != n * 4) { c.off = n + 1; return c; }
    for (std::size_t i = 0; i < n; ++i) {
        if (!mask[i]) continue;
        ++c.masked;
        const float open = rgb(f.unshadowed, i) - rgb(f.dark, i), fill = rgb(f.fill_free, i) - rgb(f.sun, i);
        if (!(open > kLeastLight) || !(fill > kLeastLight) || !(fill > 0.05f * open)) continue;
        ++c.measured;
        const float factor = std::clamp((rgb(f.sun, i) - rgb(f.dark, i)) / open, 0.0f, 1.0f);
        const float error = std::fabs(rgb(f.fill_main, i) - rgb(f.sun, i) - factor * fill) / fill;
        c.worst = std::max(c.worst, error);
        // three hundredths, and the steps of the 16 bit floats the fill's light is a difference of
        if (!(error <= 0.03f + 2e-3f * rgb(f.fill_free, i) / fill)) ++c.off;
        else if (factor < 0.05f) ++c.shadowed;
        else if (factor > 0.95f) ++c.lit;
    }
    return c;
}

// the pixels where two frames differ: what a frame draws over one without it
inline std::vector<bool> differing(const std::vector<float>& a, const std::vector<float>& b) {
    std::vector<bool> mask(a.size() / 4, false);
    if (a.size() != b.size()) return mask;
    for (std::size_t i = 0; i < mask.size(); ++i)
        mask[i] = std::fabs(a[i * 4] - b[i * 4]) > 1e-4f || std::fabs(a[i * 4 + 1] - b[i * 4 + 1]) > 1e-4f || std::fabs(a[i * 4 + 2] - b[i * 4 + 2]) > 1e-4f;
    return mask;
}

}  // namespace jage::renderer::fill_test
