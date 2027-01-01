// source: own, manual 60 "Railway frames"
#include "rail_detail.hpp"
#include <tuple>
#include "jage/core/saturate.hpp"

namespace jage::roads::rail {
namespace {
struct Span {
    std::size_t track;
    const Line* line;
    Text id;
    double from, to;
    RailPoint start, delta;
};

double det(RailPoint a, RailPoint b) { return a.x*b.z-a.z*b.x; }

void meet(const Span& a, const Span& b, Railway& result) {
    if (a.line == b.line || a.track >= result.tracks.size()) return;
    const auto offset = b.start-a.start;
    const double area = det(a.delta,b.delta);
    if (std::abs(area) < 1e-8) return;
    const double u = det(offset,b.delta)/area, v = det(offset,a.delta)/area;
    if (u < -1e-8 || u > 1+1e-8 || v < -1e-8 || v > 1+1e-8) return;
    double x = a.from+u*(a.to-a.from), y = b.from+v*(b.to-b.from);
    for (int i = 0; i < 4; ++i) {
        const auto p = level(a.line->at(x)), q = level(b.line->at(y));
        const auto d = q.centre-p.centre;
        const double s = det(p.forward,q.forward);
        if (std::abs(s) < 0.05) return;
        x = std::clamp(x+det(d,q.forward)/s,0.,a.line->length());
        y = std::clamp(y+det(d,p.forward)/s,0.,b.line->length());
    }
    const auto p = level(a.line->at(x)), q = level(b.line->at(y));
    const auto d = q.centre-p.centre;
    if (std::abs(d.y) > 0.25 || d.x*d.x+d.z*d.z > 1e-6) return;
    const bool diamond = b.track < result.tracks.size();
    if (diamond && std::min({x,y,a.line->length()-x,b.line->length()-y}) < 0.01) return;
    auto& t = result.tracks[a.track];
    if (t.suspended || (diamond && result.tracks[b.track].suspended)) return;
    const auto road = b.line->at(y);
    const double half = std::max(road.left,road.right);
    const double radius = (half+0.5+t.board_edge()*std::abs(dot(p.forward,q.forward)))/std::abs(det(p.forward,q.forward));
    t.level.push_back({x-radius,x+radius});
    if (diamond) result.tracks[b.track].level.push_back({y-radius,y+radius});
    else t.decks.push_back({std::max(0.,x-radius),std::min(t.line.length(),x+radius)});
    result.crossings.push_back({a.track,std::string(b.id),x,y,half,q,diamond});
}
}  // namespace

bool intersections(const Document& d, Kinds kinds, const Lines& lines, Railway& result, Problems& problems) {
    if (result.tracks.empty()) return true;
    using Cell = std::pair<int,int>;
    std::map<Cell,std::vector<std::size_t>> cells;
    std::vector<Span> spans;
    std::size_t work = 0;
    const auto add = [&](const Line& line, Text id, std::size_t track) {
        const auto cell = [](double x) { return core::saturate_cast<int>(std::floor(x/16)); };
        if (line.length() > 2000000) return false;
        RailPoint p = level(line.at(0)).centre;
        for (double m = 0; m < line.length(); m += 4) {
            const double last = std::min(m+4,line.length());
            const auto q = level(line.at(last)).centre;
            if (spans.size() >= 1000000 || std::abs(q.x) > 1e9 || std::abs(q.z) > 1e9) return false;
            const Span span{track,&line,id,m,last,p,q-p};
            for (int i = cell(std::min(p.x,q.x)); i <= cell(std::max(p.x,q.x)); ++i)
                for (int j = cell(std::min(p.z,q.z)); j <= cell(std::max(p.z,q.z)); ++j) {
                    auto& bucket = cells[{i,j}];
                    for (auto k : bucket) {
                        if (++work > 10000000 || result.crossings.size() >= 65536) return false;
                        meet(spans[k],span,result);
                    }
                    if (track < result.tracks.size()) bucket.push_back(spans.size());
                }
            spans.push_back(span);
            p = q;
        }
        return true;
    };
    const auto fail = [&] {
        problems.push_back({"network","ways","Split the network into smaller areas for the railway crossing check."});
        return false;
    };
    for (std::size_t i = 0; i < result.tracks.size(); ++i)
        if (!add(result.tracks[i].line,result.tracks[i].id,i)) return fail();
    for (const auto& w : d.ways) {
        if (result.find(w.id) != result.tracks.size()) continue;
        const auto* kind = find_kind(w.kind,kinds);
        if (!kind || !std::any_of(kind->strips.begin(),kind->strips.end(),[](const Strip& strip) {
                return strip.use == "drive" || strip.use == "bus";
            })) continue;
        if (!add(lines.find(w.id)->second,w.id,result.tracks.size())) return fail();
    }
    auto& list = result.crossings;
    std::sort(list.begin(),list.end(),[](const auto& a, const auto& b) {
        return std::tie(a.track,a.other,a.metre) < std::tie(b.track,b.other,b.metre);
    });
    list.erase(std::unique(list.begin(),list.end(),[](const auto& a, const auto& b) {
        return a.track == b.track && a.other == b.other && std::abs(a.metre-b.metre) < 0.001;
    }),list.end());
    return true;
}
}  // namespace jage::roads::rail
