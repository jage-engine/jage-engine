#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <string>

#include "jage/core/detmath.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/roads/junction.hpp"

JAGE_FP_STRICT_BEGIN

using namespace jage::roads;
namespace dm = jage::core::detmath;

inline constexpr double kPi = std::numbers::pi;
[[nodiscard]] inline double radians(double degrees) { return degrees * kPi / 180.0; }

// Angles run from east over north, and y is north, as in the drawings; the scene's z runs south.
struct Draw {
    double x = 0, y = 0, angle = 0, bend = 0, length = 45, width = 7, walk_left = 0, walk_right = 0;
};

struct Slope {
    double east = 0, north = 0, own = 0, base = 0;
};

// `more` metres of straight way behind the drawn length, on which an arm comes back to its own height.
[[nodiscard]] inline Arm arm_of(std::string id, const Draw& d, const Slope& slope = {}, double more = 0) {
    Arm arm;
    arm.id = std::move(id);
    arm.goes_on_end = true;
    arm.walk_left = d.walk_left;
    arm.walk_right = d.walk_right;
    const int n = std::max(8, static_cast<int>(d.length / 1.5));
    const double step = d.length / n;
    double x = d.x, y = d.y;
    std::vector<double> heights;
    const auto turned = [&](double s) { return s < d.length ? d.angle + d.bend * d.length / kPi * dm::sin(kPi * s / d.length) : d.angle; };
    for (int i = 0; i <= n + static_cast<int>(more / step); ++i) {
        const double s = step * i, a = turned(s);
        double sn = 0, cs = 0;
        dm::sincos(a, sn, cs);
        arm.points.push_back({s, {x, -y}, {cs, -sn}, d.width * 0.5, d.width * 0.5});
        heights.push_back(slope.base + x * slope.east + y * slope.north + slope.own * s);
        dm::sincos(turned(s + step * 0.5), sn, cs);
        x += cs * step;
        y += sn * step;
    }
    arm.height = [heights, step](double metre) {
        const double t = std::clamp(metre / step, 0.0, static_cast<double>(heights.size() - 1) - 1e-9);
        const auto i = static_cast<std::size_t>(t);
        const double climb = (heights[i + 1] - heights[i]) / step;
        return WantedHeight{heights[i] + (metre - step * static_cast<double>(i)) * climb, climb, false};
    };
    return arm;
}

inline void write_picture(const JunctionSurface& s, const Junction& in, const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    double x0 = 1e9, x1 = -1e9, z0 = 1e9, z1 = -1e9;
    for (const SurfaceVertex& v : s.vertices) {
        x0 = std::min(x0, v.x / 1024.0), x1 = std::max(x1, v.x / 1024.0);
        z0 = std::min(z0, v.z / 1024.0), z1 = std::max(z1, v.z / 1024.0);
    }
    std::fprintf(f, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"1600\" height=\"1200\" viewBox=\"%.2f %.2f %.2f %.2f\"><rect x=\"-999\" y=\"-999\" width=\"2999\" height=\"2999\" fill=\"#5d7a45\"/>", x0 - 1, z0 - 1, x1 - x0 + 2, z1 - z0 + 2);
    constexpr std::array<const char*, kStripCount> colours{"#565b60", "#8a8f94", "#4d5a66", "#4b5470", "#8a4a44", "#d9d6cd", "#000", "#a39d90", "#b8a06a", "#a33"};
    for (std::size_t k = 0; k < kStripCount; ++k) {
        if (static_cast<SurfaceStrip>(k) == SurfaceStrip::kerb_face || static_cast<SurfaceStrip>(k) == SurfaceStrip::wall) continue;
        std::fprintf(f, "<path fill=\"%s\" stroke=\"#fff\" stroke-opacity=\".25\" stroke-width=\".03\" d=\"", colours[k]);
        for (std::uint32_t t = s.strips[k].first; t < s.strips[k].first + s.strips[k].count; ++t) {
            for (std::uint32_t i = 0; i < 3; ++i) std::fprintf(f, "%s%.3f %.3f", i ? "L" : "M", s.vertices[s.triangles[3 * t + i]].x / 1024.0, s.vertices[s.triangles[3 * t + i]].z / 1024.0);
            std::fputs("Z", f);
        }
        std::fputs("\"/>", f);
    }
    if (std::getenv("JAGE_ROADS_SLOPES"))
        for (std::uint32_t t = 0; t < s.strips[4].first + s.strips[4].count; ++t) {
            std::array<double, 9> p{};
            for (std::uint32_t i = 0; i < 3; ++i) {
                const SurfaceVertex& v = s.vertices[s.triangles[3 * t + i]];
                p[3 * i] = v.x / 1024.0, p[3 * i + 1] = v.z / 1024.0, p[3 * i + 2] = static_cast<double>(v.y);
            }
            const double ax = p[3] - p[0], az = p[4] - p[1], ay = p[5] - p[2], bx = p[6] - p[0], bz = p[7] - p[1], by = p[8] - p[2], n = ax * bz - az * bx;
            const double slope = std::sqrt((ay * bz - by * az) * (ay * bz - by * az) + (by * ax - ay * bx) * (by * ax - ay * bx)) / std::fabs(n);
            std::fprintf(f, "<path fill=\"hsl(%.0f 90%% 50%%)\" d=\"M%.3f %.3fL%.3f %.3fL%.3f %.3fZ\"/>", 240 - std::min(slope / 0.3, 1.0) * 240, p[0], p[1], p[3], p[4], p[6], p[7]);
        }
    const StripRange wall = s.strips[static_cast<std::size_t>(SurfaceStrip::wall)];
    for (std::uint32_t t = 3 * wall.first; t < 3 * (wall.first + wall.count); ++t) {
        const SurfaceVertex &v = s.vertices[s.triangles[t]], &w = s.vertices[s.triangles[t % 3 == 2 ? t - 2 : t + 1]];
        std::fprintf(f, "<path stroke=\"#e02020\" stroke-width=\".2\" d=\"M%.3f %.3fL%.3f %.3f\"/>", v.x / 1024.0, v.z / 1024.0, w.x / 1024.0, w.z / 1024.0);
    }
    // kerbs below 5 cm in yellow
    for (const KerbLine& line : s.kerbs)
        for (std::size_t k = 0; k + 1 < line.low.size() + (line.closed ? 1 : 0); ++k) {
            const std::size_t n = (k + 1) % line.low.size();
            const SurfaceVertex &v = s.vertices[line.low[k]], &w = s.vertices[line.low[n]];
            if (s.vertices[line.high[k]].y - v.y > 0.05f || s.vertices[line.high[n]].y - w.y > 0.05f) continue;
            std::fprintf(f, "<path stroke=\"#ffd23c\" stroke-width=\".16\" d=\"M%.3f %.3fL%.3f %.3f\"/>", v.x / 1024.0, v.z / 1024.0, w.x / 1024.0, w.z / 1024.0);
        }
    for (const Thing& t : in.things) {
        const double x = t.at.x - static_cast<double>(s.origin_x), z = t.at.z - static_cast<double>(s.origin_z);
        double sn = 0, cs = 0;
        dm::sincos(radians(t.turn), sn, cs);
        std::vector<XZ> line = t.line;
        if (line.empty() && t.box_across > 0) line = {{-t.box_across / 2, -t.box_along / 2}, {t.box_across / 2, -t.box_along / 2}, {t.box_across / 2, t.box_along / 2}, {-t.box_across / 2, t.box_along / 2}};
        if (line.empty()) {
            std::fprintf(f, "<circle cx=\"%.2f\" cy=\"%.2f\" r=\"%.2f\" fill=\"#e0a13c\"/>", x, z, t.radius);
            continue;
        }
        std::fputs("<path fill=\"#e0a13c\" d=\"", f);
        for (std::size_t k = 0; k < line.size(); ++k) std::fprintf(f, "%s%.3f %.3f", k ? "L" : "M", x - line[k].x * cs + line[k].z * sn, z + line[k].x * sn + line[k].z * cs);
        std::fputs("Z\"/>", f);
    }
    std::fputs("</svg>", f);
    std::fclose(f);
}

// The surface's end row is the arm's own cross section, worked out here from the arm alone. Only where a thing stands
// near may its edges have moved, and then the kerb and the walks keep their widths.
[[nodiscard]] inline bool own_section(const Junction& in, const JunctionSurface& s, const ArmSweep& sweep) {
    const Arm& arm = in.arms[sweep.arm];
    const auto p = std::ranges::find_if(arm.points, [&](const ArmPoint& q) { return std::fabs(q.metre - sweep.metre) < 1e-6; });
    if (p == arm.points.end() || sweep.rows.empty()) return false;
    constexpr double kerb = 0.14, step = 1.5 / 1024;
    std::array<double, 7> off{};
    for (std::size_t i = 0; i < 7; ++i) {
        const SurfaceVertex& v = sweep.rows.front().points[i];
        const double x = static_cast<double>(s.origin_x) + v.x / 1024.0 - p->at.x, z = static_cast<double>(s.origin_z) + v.z / 1024.0 - p->at.z;
        if (std::fabs(x * p->direction.x + z * p->direction.z) > step || std::ranges::find(s.vertices, v) == s.vertices.end()) return false;
        off[i] = x * p->direction.z - z * p->direction.x;
    }
    const bool moved = std::ranges::any_of(in.things, [&](const Thing& t) { return dm::hypot(t.at.x - p->at.x, t.at.z - p->at.z) < 40; });
    const auto is = [&](double a, double b) { return std::fabs(a - b) <= step; };
    return (moved || (is(off[2], -p->right) && is(off[4], p->left))) && is(off[3], 0) && is(off[2] - off[1], kerb) && is(off[5] - off[4], kerb) && is(off[1] - off[0], arm.walk_right) &&
           is(off[6] - off[5], arm.walk_left);
}

// The last row of a sweep lies at the arm's own height, so its neighbour goes on without a step.
[[nodiscard]] inline bool own_height(const Junction& in, const JunctionSurface& s, const ArmSweep& sweep) {
    const ArmRow& row = sweep.to_end ? sweep.rows.back() : sweep.rows.front();
    const ArmRow& other = sweep.to_end ? sweep.rows.front() : sweep.rows.back();
    const Arm& arm = in.arms[sweep.arm];
    const double end = sweep.to_end ? arm.points.back().metre : arm.points.front().metre;
    const ArmRow& last = std::fabs(row.metre - end) < 1e-6 ? row : other;
    return std::fabs(last.metre - end) < 1e-6 && std::fabs(static_cast<double>(s.origin_y) + static_cast<double>(last.points[3].y) - arm.height(end).height) < 1e-3;
}

struct Steepness {
    std::size_t over = 0, unnamed = 0;
};

// Counts the triangles of the carriageway above the bound, and those of them no problem names within 20 m.
[[nodiscard]] inline Steepness steepness(const Junction& in, const JunctionSurface& s) {
    double most = 0;
    for (const Arm& arm : in.arms)
        for (const ArmPoint& p : arm.points) most = std::max(most, std::fabs(arm.height(p.metre).climb));
    const double limit = most <= 0.25 + 1e-9 ? std::min(0.25, most + 0.06) : most + 0.06;
    Steepness out;
    const StripRange last = s.strips[static_cast<std::size_t>(SurfaceStrip::cycle)];
    for (std::uint32_t t = 0; t < last.first + last.count; ++t) {
        std::array<XZ, 3> p{};
        std::array<double, 3> h{};
        for (std::uint32_t i = 0; i < 3; ++i) {
            const SurfaceVertex& v = s.vertices[s.triangles[3 * t + i]];
            p[i] = {static_cast<double>(s.origin_x) + v.x / 1024.0, static_cast<double>(s.origin_z) + v.z / 1024.0};
            h[i] = static_cast<double>(v.y);
        }
        const double ax = p[1].x - p[0].x, az = p[1].z - p[0].z, bx = p[2].x - p[0].x, bz = p[2].z - p[0].z, twice = ax * bz - az * bx;
        const double gx = ((h[1] - h[0]) * bz - (h[2] - h[0]) * az) / twice, gz = ((h[2] - h[0]) * ax - (h[1] - h[0]) * bx) / twice;
        const double longest = std::max({dm::hypot(ax, az), dm::hypot(bx, bz), dm::hypot(bx - ax, bz - az)});
        if ((dm::hypot(gx, gz) - limit) * std::fabs(twice) / longest <= 0.006) continue;
        ++out.over;
        out.unnamed += std::ranges::none_of(s.faults, [&](const Fault& f) { return f.kind == FaultKind::steep && dm::hypot(f.at.x - p[0].x, f.at.z - p[0].z) < 25.0; });
    }
    return out;
}

JAGE_FP_STRICT_END
