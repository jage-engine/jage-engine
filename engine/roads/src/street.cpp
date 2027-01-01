#include "street_work.hpp"
#include "rail_detail.hpp"
#include "jage/core/profiler.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {
namespace street {

double cross_distance(const Crossing& c, XZ p) {
    double best = 1e30;
    for (std::size_t i = 1; i < c.line.size(); ++i) {
        const XZ a = c.line[i-1], d = c.line[i]-a, dir = unit(d);
        const double s = dot(p-a,dir);
        best = std::min(best,std::max({-s,s-length(d),std::abs(dot(p-a,left(dir)))-c.width*0.5}));
    }
    return best;
}

const Cell& Work::cell(XZ p) const {
    static const Cell empty;
    const auto it = grid.find({core::saturate_cast<int>(std::floor(p.x/4)),core::saturate_cast<int>(std::floor(p.z/4))});
    return it == grid.end() ? empty : it->second;
}

Spot Work::kerb(XZ p) const {
    Spot q;
    for (const auto i : cell(p).edges) {
        const auto& e = edges[i];
        const double t = along(p,e.a,e.b), d = length(p-(e.a+(e.b-e.a)*t));
        if (d >= q.d) continue;
        q.d = d;
        q.m = e.metre + t*length(e.b-e.a);
        q.y = e.low_a+(e.low_b-e.low_a)*t;
        q.h = e.high_a+(e.high_b-e.high_a)*t-q.y;
    }
    return q;
}
Position Work::nearest(XZ p) const {
    Position q;
    for (const auto& [i,j] : cell(p).lines) {
        const auto& arm = area.arms[i];
        const auto& a = arm.points[j-1];
        const auto& b = arm.points[j%arm.points.size()];
        const double t = along(p,a.at,b.at);
        const XZ delta = p-(a.at+(b.at-a.at)*t);
        const double d = length(delta);
        if (d >= q.distance) continue;
        const double end = b.metre < a.metre ? a.metre+length(b.at-a.at) : b.metre;
        q = {i,a.metre+(end-a.metre)*t,dot(delta,left(unit(b.at-a.at))),d};
    }
    return q;
}

void Work::index() {
    out.origin_x = base.origin_x;
    out.origin_y = base.origin_y;
    out.origin_z = base.origin_z;
    for (std::size_t i = 0; i < area.arms.size(); ++i) {
        const auto& arm = area.arms[i];
        for (std::size_t j = 1; j < arm.points.size() + (arm.ring ? 1u : 0u); ++j) {
            const auto& a = arm.points[j-1];
            const auto& b = arm.points[j%arm.points.size()];
            const double pad = std::max({a.left,a.right,b.left,b.right})+std::max(arm.walk_left,arm.walk_right)+3;
            cells(std::array{a.at,b.at},pad,[&](Cell& c) { c.lines.emplace_back(i,j); });
        }
    }
    for (const auto& k : base.kerbs) {
        double m = 0;
        for (std::size_t j = 1; j < k.low.size() + (k.closed ? 1u : 0u); ++j) {
            const std::size_t next = j%k.low.size();
            const auto a = k.low[j-1], b = k.low[next];
            cells(std::array{base.world(a),base.world(b)},4,[&](Cell& c) { c.edges.push_back(edges.size()); });
            edges.push_back({base.world(a),base.world(b),base.height(a),base.height(b),
                             base.height(k.high[j-1]),base.height(k.high[next]),m});
            m += length(edges.back().b-edges.back().a);
        }
    }
}
namespace {
void check_lows(Work& w) {
    struct Step { double height = 0; Position position; };
    std::map<std::string,Step> high;
    const auto record = [&](const std::string& id, double height, const Position& pos) {
        auto& step = high[id];
        if (height > step.height) step = {height,pos};
    };
    for (const auto& e : w.edges) {
        for (const double t : {0.0,0.5,1.0}) {
            const XZ at = e.a+(e.b-e.a)*t;
            const double h = (e.high_a-e.low_a)*(1-t)+(e.high_b-e.low_b)*t;
            if (h <= 0.0301) continue;
            const auto pos = w.nearest(at);
            for (const auto& x : w.area.crossings)
                if (cross_distance(x,at) <= 0.00001) record(x.id,h,pos);
            const auto& arm = w.area.arms[pos.arm];
            const auto& names = w.plans[pos.arm].lows;
            for (std::size_t j = 0; j < arm.kerbs.size(); ++j) {
                const auto& k = arm.kerbs[j];
                if (k.left != (pos.side > 0) || pos.m < k.from || pos.m > k.to) continue;
                const auto& id = j < names.size() ? names[j] : arm.id;
                record(id,h,pos);
            }
        }
    }
    for (const auto& [id,step] : high)
        w.problems.push_back({id,"kerb",id + " has a step of " + decimal(step.height) + " m. The crossing limit is 0.030 m.",
                              Level::error,{w.area.arms[step.position.arm].id,step.position.m,step.height,0.030}});
}

// The intervals a segment spends on a given strip, with touching triangles joined.
using Intervals = std::vector<std::pair<double,double>>;
Intervals intervals(const JunctionSurface& base, StripType strip, XZ a, XZ b) {
    const auto range = base.strips[static_cast<std::size_t>(strip)];
    const XZ d = unit(b-a);
    Intervals pieces, joined;
    for (std::uint32_t j = range.first; j < range.first+range.count; ++j) {
        double lo = 0, hi = length(b-a);
        const auto point = [&](std::uint32_t k) { return base.world(base.triangles[3*j+k%3]); };
        for (std::uint32_t k = 0; k < 3; ++k) {
            const XZ p = point(k), n = left(point(k+1)-p);
            const double f = dot(n,a-p), g = dot(n,d);
            if (g > 0) lo = std::max(lo,-f/g);
            else if (g < 0) hi = std::min(hi,-f/g);
            else if (f < 0) hi = -1;
        }
        if (hi > lo) pieces.emplace_back(lo,hi);
    }
    std::sort(pieces.begin(),pieces.end());
    for (const auto& pair : pieces) {
        if (joined.empty() || pair.first > joined.back().second+0.001) joined.push_back(pair);
        else joined.back().second = std::max(joined.back().second,pair.second);
    }
    return joined;
}
void refuges(Work& w) {
    for (const auto& x : w.area.crossings) {
        double total = 0;
        Intervals runs;
        for (std::size_t i = 1; i < x.line.size(); ++i) {
            const XZ a = x.line[i-1], b = x.line[i];
            for (const auto& [lo,hi] : intervals(w.base,StripType::passage,a,b)) {
                if (runs.empty() || total+lo > runs.back().second+0.001) runs.emplace_back(total+lo,total+hi);
                else runs.back().second = total+hi;
            }
            total += length(b-a);
        }
        if (runs.empty()) continue;
        const auto pos = w.nearest((x.line.front()+x.line.back())*0.5);
        const double least = w.plans[pos.arm].at(pos.m).refuge;
        for (const auto& [lo,hi] : runs)
            if (hi-lo < least-0.001)
                w.problems.push_back({x.id,"refuge",x.id + " has " + decimal(hi-lo) + " m to wait. It needs " + decimal(least) + " m.",
                    Level::warning,{w.area.arms[pos.arm].id,pos.m,hi-lo,least}});
    }
}

void room(Work& w) {
    for (const auto& foot : w.area.things) {
        const auto p = w.nearest(foot.at);
        if (p.distance > 1e6) continue;
        const auto& arm = w.area.arms[p.arm];
        const double walk = p.side > 0 ? arm.walk_left : arm.walk_right;
        if (walk <= 0) continue;
        const auto& points = arm.points;
        auto at = std::lower_bound(points.begin(),points.end(),p.m,[](const ArmPoint& a,double m) { return a.metre < m; });
        if (at == points.end()) at = points.end()-1;
        const XZ outwards = left(at->direction)*(p.side > 0 ? 1 : -1);
        XZ axis;
        dm::sincos(foot.turn*0.017453292519943295,axis.x,axis.z);
        double extent = std::max(foot.radius,0.5*(foot.box_across*std::abs(dot(outwards,left(axis)))+
                                               foot.box_along*std::abs(dot(outwards,axis))));
        for (const XZ v : foot.line) extent = std::max(extent,std::abs(dot(outwards,left(axis)*v.x+axis*v.z)));
        const auto& style = w.plans[p.arm].at(p.m);
        const double side = std::abs(p.side), road = p.side > 0 ? at->left : at->right;
        if (std::abs(side-road) > extent+walk+style.passage) continue;
        const XZ start = foot.at-outwards*side;
        const auto spans = intervals(w.base,StripType::pavement,start,foot.at+outwards*(extent+walk+style.passage));
        double space = 0;
        bool beside = false;
        for (const auto& [inner,outer] : spans) {
            if (side+extent < inner-style.passage || side-extent > outer+style.passage) continue;
            beside = true;
            space = std::max({space,std::min(outer,side-extent)-inner,outer-std::max(inner,side+extent)});
        }
        if (!beside && (side+extent < road || side-extent > road+walk)) continue;
        if (space < style.passage)
            w.problems.push_back({foot.id,"passage",foot.id + " at " + arm.id + " + " + decimal(p.m) +
                " m leaves " + decimal(space) + " m of walk. It needs " + decimal(style.passage) + " m.",
                Level::warning,{arm.id,p.m,space,style.passage}});
    }
}
Street finish(const Junction& area, const JunctionSurface& base, const std::vector<Plan>& plans,
              Problems& problems, StreetLevel level, const Railway& railway) {
    for (const auto& fault : base.faults) {
        auto& problem = problems.emplace_back(fault.problem);
        if (fault.first >= 0 && static_cast<std::size_t>(fault.first) < area.arms.size() &&
            (problem.field == "needs.lane" || problem.field == "needs.answer")) {
            problem.measure.way = area.arms[static_cast<std::size_t>(fault.first)].id;
            problem.measure.actual = fault.amount;
        }
    }
    if (base.triangles.empty() || plans.empty()) return {};
    Work w{area,base,plans,problems,level};
    w.index();
    for (const auto& t : railway.tracks) {
        const double edge = t.board_edge();
        const auto plan = [](RailPoint p) { return XZ{p.x,p.z}; };
        if (!rail::boards(t,[&](RailFrame a, RailFrame b, bool, bool) {
            if (w.decks.size() >= 100000) return false;
            const auto corners = std::array{plan(a.point(-edge)),plan(b.point(-edge)),plan(b.point(edge)),plan(a.point(edge))};
            w.cells(corners,4,[&](Cell& c) { c.decks.push_back(w.decks.size()); });
            w.decks.push_back({corners,a.centre.y,b.centre.y});
            return true;
        })) {
            problems.push_back({t.id,"rail","Split the street into areas with shorter level crossings."});
            return {};
        }
    }
    check_lows(w);
    refuges(w);
    room(w);
    w.furnish();
    w.markings();
    if (!w.full) w.mesh();
    if (w.full) {
        problems.push_back({"network","street","Use a smaller street area for this density of detail."});
        return {};
    }
    return std::move(w.out);
}
}  // namespace
}  // namespace street

Street build_street(const Document& d, Kinds kinds, const Ground& ground, Problems& problems, StreetLevel level) {
    StreetReview review;
    return build_street(d,kinds,ground,problems,level,review);
}

Street build_street(const Document& d, Kinds kinds, const Ground& ground, Problems& problems, StreetLevel level, StreetReview& review) {
    JAGE_PROFILE_ZONE("roads.street","roads");
    Junction area;
    std::vector<street::Plan> plans;
    street::prepare(d,kinds,ground,area,plans,problems);
    review = {};
    if (has_errors(problems)) {
        review.feet = std::move(area.things);
        return {};
    }
    Railway railway;
    for (const auto& way : d.ways) {
        const auto* kind = find_kind(way.kind,kinds);
        if (!railway_kind(kind)) continue;
        Problems checks;
        build_railway(d,kinds,ground,railway,checks);
        for (auto& issue : checks) {
            issue.level = Level::warning;
            problems.push_back(std::move(issue));
        }
        break;
    }
    auto base = build_junction(area);
    auto mesh = street::finish(area,base,plans,problems,level,railway);
    for (const auto& c : base.contacts) {
        if (c.answer != RoadAnswer::Island || c.needed <= c.width) continue;
        const auto& id = area.things[c.thing].id;
        problems.push_back({id,"needs.answer","Island for " + id + " is wider than " + area.arms[c.arm].id +
            " at " + street::decimal(c.metre) + " m.",Level::warning,
            {area.arms[c.arm].id,c.metre,c.width,c.needed}});
    }
    for (auto& arm : area.arms) review.arms.push_back(std::move(arm.id));
    review.feet = std::move(area.things);
    review.contacts = std::move(base.contacts);
    review.answers = std::move(base.things);
    return mesh;
}

Street build_street(const Junction& area, const JunctionSurface& surface, Problems& problems, StreetLevel level) {
    std::vector<street::Plan> plans(area.arms.size());
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const auto& a = area.arms[i];
        if (a.points.empty()) return {};
        plans[i].lanes = {{0,a.points.front().left,false},{-a.points.front().right,0,true}};
        plans[i].waits_start = plans[i].waits_end = a.rank < 0;
    }
    return street::finish(area,surface,plans,problems,level,{});
}

std::uint64_t Street::mesh_bytes() const noexcept {
    std::uint64_t n = 0;
    for (const auto& b : batches) n += b.vertices.size()*sizeof(StreetVertex)+b.indices.size()*sizeof(std::uint32_t);
    return n;
}
std::size_t Street::triangles() const noexcept {
    std::size_t n = 0;
    for (const auto& b : batches) n += b.indices.size()/3;
    return n;
}
std::size_t Street::draws() const noexcept {
    std::size_t n = 0;
    for (const auto& b : batches) n += !b.indices.empty();
    return n;
}
}  // namespace jage::roads
JAGE_FP_STRICT_END
