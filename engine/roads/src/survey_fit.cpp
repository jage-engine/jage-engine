#include "survey_data.hpp"

#include <limits>

namespace jage::roads::survey {
namespace {
struct Span {
    std::size_t first = 0, last = 0;
    XZ start, end;
    double error = 0;
};

// Fit a circle through both ends in chord coordinates. Its signed centre offset is the only unknown.
bool candidate(std::span<const XZ> path, double tolerance, Span& s) {
    const XZ a = path[s.first], chord = path[s.last]-a;
    const double n = length(chord);
    if (n < 0.001) return false;
    const XZ axis = unit(chord), side = left(axis);
    double max_side = 0, yy = 0, rhs = 0, prev = 0;
    for (auto i = s.first+1; i < s.last; ++i) {
        const XZ delta = path[i]-a;
        const double x = dot(delta,axis), y = dot(delta,side);
        if (x < prev-tolerance || x > n+tolerance) return false;
        prev = x;
        max_side = std::max(max_side,dm::hypot(y,x-std::clamp(x,0.,n)));
        yy += y*y;
        rhs += y*(y*y+x*(x-n));
    }
    if (max_side <= tolerance) {
        s.start = s.end = axis;
        s.error = max_side;
        return true;
    }
    if (yy == 0) return false;
    const double offset = rhs/(2*yy);
    const double radius = dm::hypot(offset,n/2);
    const XZ centre = chord*0.5+side*offset;
    for (auto i = s.first+1; i < s.last; ++i) {
        const XZ delta = path[i]-a;
        const double along = dot(delta,axis);
        const double error = std::abs(dot(delta,delta)-2*dot(delta,centre))/(length(delta-centre)+radius);
        if (error > tolerance || (dot(delta,side)*offset > 0 && along > tolerance && along < n-tolerance &&
                                  std::abs(dot(delta,side)) > tolerance)) return false;
        s.error = std::max(s.error,error);
    }
    const XZ u = axis*(std::abs(offset)/radius), v = side*std::copysign(n/(2*radius),offset);
    s.start = u-v;
    s.end = u+v;
    return true;
}

bool partition(std::span<const XZ> path, Data& data, std::vector<Span>& spans) {
    Span whole{0,path.size()-1,{},{},0};
    if (candidate(path,data.tolerance,whole)) { spans.push_back(whole); return true; }
    struct Best {
        std::size_t count = std::numeric_limits<std::size_t>::max();
        double error = 0;
        Span span;
    };
    std::vector<Best> best(path.size());
    best[0].count = 0;
    for (std::size_t i = 0; i+1 < path.size(); ++i) {
        std::size_t misses = 0;
        for (auto j = i+1; j < path.size(); ++j) {
            if (best[j].count < best[i].count+1) continue;
            if (!data.spend(j-i)) return false;
            Span s{i,j,{},{},0};
            if (!candidate(path,data.tolerance,s)) {
                if (++misses >= 8 && path.size() > 500) break;
                continue;
            }
            misses = 0;
            const double error = best[i].error + s.error*s.error;
            if (best[j].count > best[i].count+1 || best[j].error > error) best[j] = {best[i].count+1,error,s};
        }
    }
    for (auto j = path.size()-1; j; j = best[j].span.first) spans.push_back(best[j].span);
    std::reverse(spans.begin(),spans.end());
    return true;
}

XZ tangent(const std::vector<Span>& spans, std::size_t i) {
    if (!i) return spans.front().start;
    if (i == spans.size()) return spans.back().end;
    const auto& a = spans[i-1];
    const auto& b = spans[i];
    const auto weighted = a.end*static_cast<double>(a.last-a.first) + b.start*static_cast<double>(b.last-b.first);
    return length(weighted) < 1e-8 ? b.start : unit(weighted);
}
}  // namespace

bool fit(std::span<const XZ> path, Way& way, Data& data) {
    std::vector<Span> spans;
    if (path.size() < 2 || !partition(path,data,spans)) return false;
    const Ground flat = [](XZ) { return 0.; };
    for (;;) {
        way.points.clear();
        way.points.reserve(spans.size()+1);
        for (std::size_t i = 0; i <= spans.size(); ++i) {
            const auto idx = i ? spans[i-1].last : 0;
            auto& p = way.points.emplace_back();
            p.at = path[idx];
            p.id = survey_id('q',way.id,idx+1 == path.size() ? 0 : idx+1,0);
            p.dir = mm(angle(tangent(spans,i)));
        }
        if (spans.size() == 1 && spans.front().start.x == spans.front().end.x && spans.front().start.z == spans.front().end.z) {
            way.points.front().dir.reset();
            way.points.back().dir.reset();
            return true;
        }
        std::vector<Span> next;
        for (std::size_t i = 0; i < spans.size(); ++i) {
            const auto& s = spans[i];
            if (!data.spend(s.last-s.first)) return false;
            Way pair_way;
            pair_way.points = {way.points[i],way.points[i+1]};
            Problems errors;
            const auto curve = Line::build(pair_way,Kind{},flat,errors);
            if (!errors.empty()) return false;
            double worst = data.tolerance;
            std::size_t split = 0;
            for (auto j = s.first+1; j < s.last; ++j) {
                const double off = curve.nearest(path[j]).distance;
                if (off > worst) { worst = off; split = j; }
            }
            if (!split) next.push_back(s);
            else {
                for (Span part : {Span{s.first,split,{},{},0}, Span{split,s.last,{},{},0}}) {
                    if (!candidate(path,data.tolerance,part)) part.start = part.end = unit(path[part.last]-path[part.first]);
                    next.push_back(part);
                }
            }
        }
        if (next.size() == spans.size()) return true;
        spans = std::move(next);
    }
}
}  // namespace jage::roads::survey
