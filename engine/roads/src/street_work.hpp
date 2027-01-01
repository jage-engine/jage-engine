#pragma once
#include <map>
#include "detail.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"
#include "jage/roads/street.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::street {
using namespace detail;
namespace dm = core::detmath;
using Material = StreetMaterial;
using Detail = StreetDetail;
using StripType = SurfaceStrip;
inline XZ operator+(XZ a, XZ b) { return {a.x + b.x,a.z + b.z}; }
inline XZ operator-(XZ a, XZ b) { return {a.x - b.x,a.z - b.z}; }
inline XZ operator*(XZ a, double s) { return {a.x * s,a.z * s}; }
inline XZ left(XZ a) { return {a.z,-a.x}; }
inline double dot(XZ a, XZ b) { return a.x * b.x + a.z * b.z; }
inline double length(XZ a) { return dm::hypot(a.x,a.z); }
inline XZ unit(XZ a) { return a * (1 / std::max(length(a),1e-12)); }
inline double along(XZ p, XZ a, XZ b) {
    return std::clamp(dot(p-a,b-a) / std::max(1e-16,dot(b-a,b-a)),0.0,1.0);
}
inline float small(double x) { return static_cast<float>(x); }

struct Change {
    double from, to;
    Value values;
};
struct Lane {
    double right, left;
    bool forward;
};
struct Plan {
    StreetStyle style;
    std::vector<Change> changes;
    std::vector<Lane> lanes;
    std::vector<std::string> lows;
    std::vector<std::size_t> bus;
    double max_climb = 0.1, half_width = 0;
    bool waits_start = false, waits_end = false;
    [[nodiscard]] StreetStyle at(double m) const;
};
struct Profiles {
    std::map<Text,Plan> by_way;
    std::vector<Crossing> crossings;
};
[[nodiscard]] Profiles profiles(const Document& d, Kinds kinds, const Lines& lines, Problems& problems);
void settings(const Value& values, StreetStyle& style, Text id, Problems* problems);
void prepare(const Document& network, Kinds kinds, const Ground& ground, Junction& area, std::vector<Plan>& plans, Problems& problems);

struct Edge {
    XZ a, b;
    double low_a, low_b, high_a, high_b, metre;
};
struct Spot {
    double d = 1e9, m = 0, y = 0, h = 0;
};
struct Position {
    std::size_t arm = 0;
    double m = 0, side = 0, distance = 1e9;
};
struct Mask {
    Detail detail;
    std::vector<XZ> loop;
    XZ low, high;
    std::size_t inlet = SIZE_MAX;
};
struct Deck {
    std::array<XZ,4> corners;
    double start, end;
};
struct Cell {
    std::vector<std::size_t> edges, masks, decks;
    std::vector<std::pair<std::size_t,std::size_t>> lines;
};
struct Work {
    const Junction& area;
    const JunctionSurface& base;
    const std::vector<Plan>& plans;
    Problems& problems;
    StreetLevel level;
    Street out{};
    std::vector<Edge> edges{};
    std::vector<Deck> decks{};
    std::vector<Mask> masks{};
    std::map<std::pair<int,int>,Cell> grid{};
    bool full = false;

    // Clip the footprint to each row before finding its columns, even for a two-point arm.
    template<class F> void cells(std::span<const XZ> loop, double pad, F visit) {
        const auto key = [](double x) { return core::saturate_cast<int>(std::floor(x / 4)); };
        const auto [low,high] = std::minmax_element(loop.begin(),loop.end(),[](XZ a,XZ b) { return a.z < b.z; });
        const int last = key(high->z+pad);
        for (int z = key(low->z-pad); z <= last; ++z) {
            const double bottom = 4.0*z-pad, top = 4.0*z+4+pad;
            double lo = 1e30, hi = -1e30;
            XZ a = loop.back();
            for (const XZ b : loop) {
                if (std::min(a.z,b.z) <= top && std::max(a.z,b.z) >= bottom) {
                    const auto x = [&](double y) { return a.x+(b.x-a.x)*std::clamp((y-a.z)/(b.z-a.z),0.0,1.0); };
                    const double u = a.z == b.z ? a.x : x(bottom), v = a.z == b.z ? b.x : x(top);
                    lo = std::min({lo,u,v});
                    hi = std::max({hi,u,v});
                }
                a = b;
            }
            const int right = key(hi+pad);
            for (int x = key(lo-pad); x <= right; ++x) visit(grid[{x,z}]);
        }
    }
    [[nodiscard]] const Cell& cell(XZ p) const;
    [[nodiscard]] Spot kerb(XZ p) const;
    [[nodiscard]] Position nearest(XZ p) const;
    void index();
    void mark(Detail detail, std::vector<XZ> loop, std::size_t inlet = SIZE_MAX);
    void box(Detail detail, XZ centre, XZ dir, double width, double size, std::size_t inlet = SIZE_MAX);
    void markings();
    void furnish();
    void mesh();
};
[[nodiscard]] double cross_distance(const Crossing& c, XZ p);
[[nodiscard]] double noise(XZ p, double seed);
}  // namespace jage::roads::street
JAGE_FP_STRICT_END
