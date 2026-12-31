#include "survey_data.hpp"

namespace jage::roads::survey {
namespace {
struct Edge {
    Road* road;
    XZ a, b;
    bool first, last;
    double lo() const { return std::min(a.x,b.x); }
    double hi() const { return std::max(a.x,b.x); }
};

struct Node {
    XZ at;
    std::string id;
    int layer;
};

bool meets(const Edge& a, const Edge& b, double join, XZ& at) {
    const auto u = a.b-a.a, v = b.b-b.a;
    const double d = cross(u,v);
    if (std::abs(d) > 1e-12) {
        const double t = cross(b.a-a.a,v)/d, s = cross(b.a-a.a,u)/d;
        if (t >= 0 && t <= 1 && s >= 0 && s <= 1) { at = a.a+u*t; return true; }
    }
    const auto near = [&](XZ p, const Edge& e) {
        const auto l = e.b-e.a;
        const double n = dot(l,l);
        if (n == 0) return false;
        const auto q = e.a+l*std::clamp(dot(p-e.a,l)/n,0.,1.);
        if (length(q-p) > join) return false;
        at = q;
        return true;
    };
    return (a.first && near(a.a,b)) || (a.last && near(a.b,b)) || (b.first && near(b.a,a)) || (b.last && near(b.b,a));
}

bool crossings(Network& net, std::map<std::string,XZ>& positions) {
    std::vector<Edge> edges;
    for (auto& [key,road] : net.roads) {
        road.cuts = {{0,""},{mm(road.line.length()),""}};
        const auto path = road.line.points(std::min(0.005,net.data.tolerance*0.1));
        if (path.empty() || edges.size()+path.size() > 400000) return net.fail(key,"exceeds the line subdivision limit");
        for (std::size_t i = 1; i < path.size(); ++i)
            edges.push_back({&road,path[i-1],path[i],i == 1,i+1 == path.size()});
    }
    std::stable_sort(edges.begin(),edges.end(),[](const Edge& a, const Edge& b){ return a.lo() < b.lo(); });
    const double join = net.data.join;
    std::multimap<double,Node> nodes;
    std::map<std::string,std::uint32_t> serial;
    for (std::size_t i = 0; i < edges.size(); ++i) {
        const auto& a = edges[i];
        for (std::size_t j = i+1; j < edges.size() && edges[j].lo() <= a.hi()+join; ++j) {
            const auto& b = edges[j];
            if (!net.data.spend(1)) return net.fail("survey","exceeds the intersection work limit");
            if (a.road == b.road || a.road->layer != b.road->layer ||
                std::max(a.a.z,a.b.z)+join < std::min(b.a.z,b.b.z) ||
                std::max(b.a.z,b.b.z)+join < std::min(a.a.z,a.b.z)) continue;
            XZ p;
            if (!meets(a,b,join,p)) continue;
            p = snap(p);
            const double radius = std::max(0.001,join);
            auto it = nodes.lower_bound(p.x-radius);
            while (it != nodes.end() && it->first <= p.x+radius) {
                if (!net.data.spend(1)) return net.fail("survey","exceeds the node work limit");
                if (it->second.layer == a.road->layer && length(it->second.at-p) <= radius) break;
                ++it;
            }
            if (it == nodes.end() || it->first > p.x+radius) {
                if (nodes.size() >= 16384) return net.fail("survey","has too many junctions");
                const auto ids = std::minmax(a.road->way.id,b.road->way.id);
                const std::string name = ids.first+ids.second;
                const auto id = survey_id('k',"junction/"+name,++serial[name],0);
                it = nodes.emplace(p.x,Node{p,id,a.road->layer});
                positions.emplace(id,p);
                net.base.nodes.emplace_back(Object{{"id",id},{"as","junction"},{"at",pair(p)}});
            }
            const auto& node = it->second;
            for (Road* road : {a.road,b.road}) {
                if (!net.data.spend(road->way.points.size())) return net.fail(node.id,"exceeds the join work limit");
                const double end = mm(road->line.length());
                double m = mm(road->line.nearest(node.at).metre);
                if (m <= radius || end-m <= radius) m = m < end*0.5 ? 0 : end;
                auto& cut = road->cuts[m];
                if (!cut.empty() && cut != node.id) return net.fail(road->way.id,"has ambiguous joined ends");
                if (cut.empty()) net.joins.emplace_back(Object{{"way",road->way.id},{"point",m},{"node",node.id},{"at",pair(node.at)}});
                cut = node.id;
            }
        }
    }
    return true;
}

double half_at(const std::vector<Width>& side, double m) {
    auto it = std::lower_bound(side.begin(),side.end(),m,[](const Width& w, double t){ return w.to < t; });
    if (it == side.end()) return side.back().b;
    if (it->to == m && !it->measured && std::next(it) != side.end()) ++it;
    return mm(it->at(m));
}

struct Previous {
    std::map<Text,const Way*> ways;
    std::set<Text> edits;
};

// Reserve exact point matches before an inserted vertex can take an old ordinal.
bool keep_points(Network& net, Way& way, const Previous& previous) {
    const auto found = previous.ways.find(way.id);
    if (found == previous.ways.end()) return true;
    const auto& old = found->second->points;
    auto& points = way.points;
    using Position = std::pair<double,double>;
    const auto position = [](const Point& p) { return Position{p.at.x,p.at.z}; };
    std::map<Position,std::size_t> index, counts;
    std::set<std::string> reserved;
    for (std::size_t i = 0; i < old.size(); ++i) {
        auto [it,unique] = index.emplace(position(old[i]),i);
        if (!unique) it->second = old.size();
        reserved.insert(old[i].id);
    }
    for (const auto& p : points) ++counts[position(p)];
    std::vector<std::size_t> match(points.size(),old.size());
    bool forward = old.size() == points.size(), reverse = forward;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto at = position(points[i]);
        const auto it = index.find(at);
        if (it == index.end() || it->second == old.size() || counts[at] != 1) continue;
        match[i] = it->second;
        forward = forward && match[i] == i;
        reverse = reverse && match[i] == points.size()-1-i;
    }
    if (forward && reverse) {
        const auto cost = [&](std::size_t i, std::size_t j) {
            return length(points.front().at-old[i].at)+length(points.back().at-old[j].at);
        };
        const double a = cost(0,old.size()-1), b = cost(old.size()-1,0);
        forward = a < b;
        reverse = b < a;
    }
    std::set<Text> kept;
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (forward) match[i] = i;
        if (reverse) match[i] = points.size()-1-i;
        if (match[i] == old.size()) continue;
        points[i].id = old[match[i]].id;
        kept.insert(old[match[i]].id);
    }
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (match[i] != old.size()) continue;
        auto& id = points[i].id;
        if (!kept.contains(id) && previous.edits.contains(way.id+"."+id))
            return net.fail(way.id+"."+id,"has an ambiguous point edit after the survey changed");
        for (std::uint32_t part = 2; reserved.contains(id) || previous.edits.contains(way.id+"."+id); ++part) {
            if (!net.data.spend(1)) return net.fail(way.id,"exceeds the point identification limit");
            id = survey_id('q',way.id,i,part);
        }
        reserved.insert(id);
    }
    return true;
}

bool split(Network& net, Road& road, const std::map<std::string,XZ>& nodes, const Previous& previous) {
    std::map<double,const Point*> marks;
    const auto& original = road.way;
    if (!net.data.spend(original.points.size()*original.points.size())) return net.fail(original.id,"exceeds the mark work limit");
    for (const auto& p : original.points) marks[mm(*road.line.metres({p.id,0}))] = &p;
    for (const auto& side : road.sides) {
        for (const auto& w : side) {
            marks.try_emplace(w.from,nullptr);
            marks.try_emplace(w.to,nullptr);
        }
    }
    for (const auto& [m,node] : road.cuts) marks.try_emplace(m,nullptr);
    for (auto it = road.cuts.begin(); std::next(it) != road.cuts.end(); ++it) {
        const auto& [a,start] = *it;
        const auto& [b,end] = *std::next(it);
        if (!net.data.spend(road.sides[0].size()+road.sides[1].size()+road.conflicts.size())) return net.fail(original.id,"exceeds the split work limit");
        Way w;
        w.kind = original.kind;
        w.name = original.name;
        w.extra = original.extra;
        w.id = a == 0 ? original.id : survey_id('k',original.id+"/"+start,0,1);
        if (!start.empty()) w.from = start;
        if (!end.empty()) w.to = end;
        Array kerbs, conflicts;
        for (int i = 0; i < 2; ++i) {
            for (const auto& edge : road.sides[i]) {
                const double from = std::max(a,edge.from), to = std::min(b,edge.to);
                if (to <= from) continue;
                kerbs.emplace_back(Object{{"side",i ? "right" : "left"},{"from",mm(from-a)},{"to",mm(to-a)},
                    {"source",edge.source->name},{"year",edge.year},{"state",edge.measured ? "measured" : "filled"}});
            }
        }
        for (auto c : road.conflicts) {
            const double from = std::max(a,get(c,"from").as_double()), to = std::min(b,get(c,"to").as_double());
            if (to <= from) continue;
            c.set("from",mm(from-a));
            c.set("to",mm(to-a));
            c.set("length",mm(to-from));
            conflicts.push_back(std::move(c));
        }
        w.extra.emplace_back("kerbs",std::move(kerbs));
        if (!conflicts.empty()) w.extra.emplace_back("disagreements",std::move(conflicts));
        for (auto pos = marks.lower_bound(a); pos != marks.end() && pos->first <= b; ++pos) {
            const auto& [m,point] = *pos;
            Point p;
            if (point) p = *point;
            else {
                const auto s = road.line.at(m);
                p.at = snap(s.position);
                p.dir = mm(angle(s.direction));
                const auto id = m == a ? start : m == b ? end : decimal(m);
                p.id = survey_id('q',original.id+"/"+id,0,1);
            }
            if (m == a && !start.empty()) p.at = nodes.find(start)->second;
            if (m == b && !end.empty()) p.at = nodes.find(end)->second;
            p.l = half_at(road.sides[0],m);
            p.r = half_at(road.sides[1],m);
            w.points.push_back(std::move(p));
        }
        if (!keep_points(net,w,previous)) return false;
        if (!road.structure.empty() || field(w.extra,"lanes").is_number()) {
            Value set(Object{});
            if (field(w.extra,"lanes").is_number()) set.set("lanes",field(w.extra,"lanes"));
            net.base.stretches.emplace_back(Object{{"id",survey_id('k',w.id,0,2)},{"on",w.id},{"from",w.points.front().id},
                {"to",w.points.back().id},{"as",road.structure.empty() ? "ground" : road.structure},{"set",std::move(set)}});
        }
        road.parts.emplace_back(a,net.base.ways.size());
        net.base.ways.push_back(std::move(w));
    }
    return true;
}
}  // namespace

bool connect(Network& net, const Document* base, const Document* hand) {
    std::map<std::string,XZ> nodes;
    if (!crossings(net,nodes)) return false;
    Previous previous;
    if (base) for (const auto& w : base->ways) previous.ways.emplace(w.id,&w);
    if (hand) for (const auto& e : hand->edits) previous.edits.insert(str(e,"on"));
    for (auto& [key,road] : net.roads) if (!split(net,road,nodes,previous)) return false;
    return true;
}
}  // namespace jage::roads::survey
