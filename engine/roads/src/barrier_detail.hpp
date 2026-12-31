#pragma once
#include "detail.hpp"
#include "jage/core/detmath.hpp"
#include "jage/roads/barrier.hpp"

namespace jage::roads::barrier {
using namespace detail;
using Material = BarrierMaterial;
inline XZ operator+(XZ a, XZ b) { return {a.x+b.x,a.z+b.z}; }
inline XZ operator-(XZ a, XZ b) { return {a.x-b.x,a.z-b.z}; }
inline XZ operator*(XZ a, double s) { return {a.x*s,a.z*s}; }
inline XZ left(XZ a) { return {a.z,-a.x}; }
inline double dot(XZ a, XZ b) { return a.x*b.x+a.z*b.z; }
inline double cross(XZ a, XZ b) { return a.x*b.z-a.z*b.x; }
inline double length(XZ a) { return core::detmath::hypot(a.x,a.z); }
inline XZ unit(XZ a) { const double n = length(a); return n > 0 ? a*(1/n) : XZ{}; }
inline double mix(double a, double b, double t) { return t == 1 ? b : a+(b-a)*t; }
inline XZ mix(XZ a, XZ b, double t) { return a+(b-a)*t; }

struct Style {
    std::string kind, upper;
    double height = 1.2, width = 0.4, depth = 0.25, spacing = 2, course = 0.2, cap = 0.08, rail_height = 1;
    int side = 0;
    bool stepped = false, railing = false, pickets = false, wire = false, piers = false, gates = false;
    bool figures = true, shots = true, hides = true;
    std::uint8_t mask() const { return static_cast<std::uint8_t>((figures ? 1 : 0) | (shots ? 2 : 0) | (hides ? 4 : 0)); }
};

struct Row {
    XZ a, b;
    double foot = 0, walk = 0, m = 0;
    bool joint = false;
    XZ centre() const { return (a+b)*0.5; }
};

inline Row between(const Row& a, const Row& b, double t) {
    if (t <= 0) return a;
    if (t >= 1) return b;
    return {mix(a.a,b.a,t),mix(a.b,b.b,t),mix(a.foot,b.foot,t),mix(a.walk,b.walk,t),mix(a.m,b.m,t)};
}

struct Panel {
    Row a, b;
    double top_a = 0, top_b = 0;
    bool rail = false, start = false, end = false;
    std::uint32_t gate = 0;
};

struct Builder {
    Barriers& out;
    bool meshes;
    std::size_t faces = 0;
    bool full = false;
    double course = 0.2;
    void draw(const Style& style, std::span<const Panel> panels);
    void face(Material material, BarrierPoint a, BarrierPoint b, BarrierPoint c, BarrierPoint d,
              double u = 0, double du = 1, double v = 1, std::uint32_t part = 0, double v0 = 0);
};

}  // namespace jage::roads::barrier
