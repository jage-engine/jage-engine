#pragma once
#include "detail.hpp"
#include "jage/core/detmath.hpp"
#include "jage/roads/railway.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::rail {
namespace dm = core::detmath;
using namespace detail;
inline RailPoint operator+(RailPoint a, RailPoint b) { return {a.x+b.x,a.y+b.y,a.z+b.z}; }
inline RailPoint operator-(RailPoint a, RailPoint b) { return {a.x-b.x,a.y-b.y,a.z-b.z}; }
inline RailPoint operator*(RailPoint a, double s) { return {a.x*s,a.y*s,a.z*s}; }
inline double dot(RailPoint a, RailPoint b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
inline RailPoint cross(RailPoint a, RailPoint b) { return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x}; }
inline double length(RailPoint a) { return std::sqrt(dot(a,a)); }
inline RailPoint unit(RailPoint a) { return a*(1/std::max(length(a),1e-15)); }
inline double smooth(double u) {
    u = std::clamp(u,0.,1.);
    return u*u*(3-2*u);
}
inline RailFrame frame(RailPoint p, RailPoint forward, RailPoint left) {
    const auto f = unit(forward), up = unit(cross(f,left));
    return {p,f,cross(up,f),up};
}
inline RailFrame level(const Sample& s) {
    return frame({s.position.x,s.height,s.position.z},{s.direction.x,s.climb,s.direction.z},{s.direction.z,0,-s.direction.x});
}
inline double value(const Value& v, Text name, double fallback) {
    const auto* x = v.find(name);
    return x ? x->as_double() : fallback;
}
inline const Value& settings(const Object& extra) {
    for (const auto& [key,v] : extra) if (key == "rail") return v;
    static const Value empty;
    return empty;
}
template<class F> bool boards(const RailTrack& track, F visit) {
    for (auto range : track.decks) {
        for (double m = range.from; m < range.to; m += 0.5) {
            const double next = std::min(m+0.5,range.to);
            if (!visit(track.at(m),track.at(next),m == range.from,next == range.to)) return false;
        }
    }
    return true;
}
bool intersections(const Document& d, Kinds kinds, const Lines& lines, Railway& result, Problems& problems);
}  // namespace jage::roads::rail
JAGE_FP_STRICT_END
