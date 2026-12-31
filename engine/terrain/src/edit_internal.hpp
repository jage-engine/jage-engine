#pragma once
#include <vector>

#include "jage/terrain/edit.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::terrain::detail {

struct Edge {
    Point2 a, b;
    double min_x = 0, max_x = 0, min_z = 0, max_z = 0;
};

struct RingData {
    std::vector<Edge> edges;
    double min_x = 0, max_x = 0, min_z = 0, max_z = 0;
    std::vector<double> crossings;
    std::vector<std::size_t> active;
};

struct PolygonScan {
    RingData outline;
    std::vector<RingData> holes;
    Falloff falloff = Falloff::Smooth;
    double spacing = 1.0, fin = 0.0, fout = 0.0, pad_in = 0.0, pad_out = 0.0, pad_max = 0.0;
    std::vector<std::size_t> active_holes;

    void init(const Polygon& polygon, Falloff curve, double sample_spacing);
    void begin_row(double z);
    [[nodiscard]] float weight(double x, double z) const noexcept;
};

// The samples a checked stroke covers and its weight there: a polygon by rows of its scan, a disc or capsule by brush_weight.
struct Footprint {
    const Stroke& stroke;
    float spacing = 1;
    PolygonScan scan;
    std::uint32_t x0 = 0, z0 = 0, x1 = 0, z1 = 0;  // both ends included
    Footprint(const Stroke& s, float sample_spacing) : stroke(s), spacing(sample_spacing) {}
    [[nodiscard]] bool init(std::uint32_t last_x, std::uint32_t last_z, std::string& error);
    void begin_row(std::uint32_t z) { if (stroke.polygon.active()) scan.begin_row(static_cast<double>(z)); }
    [[nodiscard]] float weight(std::uint32_t x, std::uint32_t z) const noexcept {
        return stroke.polygon.active() ? scan.weight(static_cast<double>(x), static_cast<double>(z)) : brush_weight(stroke, x, z, spacing);
    }
};

[[nodiscard]] float brush_delta_with_weight(const Stroke& stroke, std::uint32_t x, std::uint32_t z, float spacing, float weight,
                                            float base, float delta, float smooth_height) noexcept;

}  // namespace jage::terrain::detail

JAGE_FP_STRICT_END
