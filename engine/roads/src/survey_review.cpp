#include "survey_data.hpp"
#include "jage/roads/survey.hpp"

#include <limits>

namespace jage::roads::survey {
namespace {
struct ArmEnd {
    std::string id;
    bool start;
    XZ direction;
    double left, right;
};

Value corner(XZ at, const ArmEnd& a, const ArmEnd& b) {
    constexpr double radius = 6;
    const auto u = a.direction, v = b.direction;
    const auto p = left(u)*(a.left+radius), q = left(v)*(-b.right-radius);
    const auto centre = at+p+u*(cross(q-p,v)/cross(u,v));
    const auto r = left(u)*-1., s = left(v);
    const double arc = dm::atan2(cross(r,s),dot(r,s));
    Array line;
    for (int i = 0; i <= 32; ++i) {
        double sn = 0, cs = 0;
        dm::sincos(arc*i/32,sn,cs);
        line.push_back(pair(centre+(r*cs-left(r)*sn)*radius));
    }
    return Object{{"pair",a.id+"|"+b.id},{"state","filled"},{"source","radius"},{"year",0},{"line",std::move(line)}};
}

struct Claim {
    const Feature* feature;
    std::string name;
    double error;
};

struct Estimate {
    std::size_t area, index;
    double reach, extent;
    std::vector<Claim> claims;
};

double distance_squared(XZ p, const Array& line) {
    XZ a = xz(line.front());
    double best = dot(p-a,p-a);
    for (std::size_t i = 1; i < line.size(); ++i) {
        const XZ b = xz(line[i]), d = b-a;
        const double n = dot(d,d);
        const XZ gap = p-a-d*(n > 0 ? std::clamp(dot(p-a,d)/n,0.,1.) : 0.);
        best = std::min(best,dot(gap,gap));
        a = b;
    }
    return best;
}

bool match_corners(Network& net, std::vector<Estimate>& estimates, const std::vector<XZ>& centres) {
    const auto entry = [&](const Estimate& e) -> Value& {
        return net.base.areas[e.area].find("surveyCorners")->as_array()[e.index];
    };
    std::size_t ordinal = 0;
    for (const auto& f : net.data.features) if (f.role() == "corner") {
        ++ordinal;
        const auto name = bounded(f.id()) ? key(f) : f.source->name+"/#"+std::to_string(ordinal);
        if (!net.data.spend(estimates.size())) return net.fail(name,"exceeds the corner work limit");
        Estimate* chosen = nullptr;
        double best = std::numeric_limits<double>::infinity();
        for (auto& e : estimates) {
            const XZ offset = f.path.front()-centres[e.area];
            if (dot(offset,offset) > e.extent*e.extent) continue;
            const auto& line = get(entry(e),"line").as_array();
            const double limit = std::min(best,e.reach*e.reach);
            double error = 0;
            for (const XZ p : f.path) {
                if (!net.data.spend(line.size())) return net.fail(name,"exceeds the corner work limit");
                error = std::max(error,distance_squared(p,line));
                if (error >= limit) break;
            }
            if (error < limit) { best = error; chosen = &e; }
        }
        if (chosen) {
            chosen->claims.push_back({&f,name,best});
            continue;
        }
        if (!net.data.spend(centres.size())) return net.fail(name,"exceeds the corner work limit");
        std::string reason = " has no junction to match.";
        const XZ middle = (f.path.front()+f.path.back())*0.5;
        for (std::size_t i = 0; i < centres.size(); ++i) {
            const double distance = length(middle-centres[i]);
            if (distance >= best) continue;
            best = distance;
            const auto& area = net.base.areas[i];
            reason = " is outside the corner reach of the nearest junction "+str(area,"id")+" at node "+str(area,"node")+".";
        }
        net.problems.push_back({name,"corner",name+reason,Level::warning});
    }
    // Keep every estimate unchanged until all lines have chosen their closest pair.
    for (auto& e : estimates) {
        if (e.claims.empty()) continue;
        std::stable_sort(e.claims.begin(),e.claims.end(),[](const Claim& a, const Claim& b) {
            if (a.error != b.error) return a.error < b.error;
            const auto& x = *a.feature->source;
            const auto& y = *b.feature->source;
            if (x.priority != y.priority) return x.priority > y.priority;
            if (x.year != y.year) return x.year > y.year;
            return a.name < b.name;
        });
        auto& c = entry(e);
        const auto& winner = e.claims.front();
        Array line;
        for (const XZ p : winner.feature->path) line.push_back(pair(p));
        c.set("line",std::move(line));
        c.set("source",winner.feature->source->name);
        c.set("year",winner.feature->source->year);
        c.set("state","measured");
        if (e.claims.size() > 1) {
            Array others;
            for (std::size_t i = 1; i < e.claims.size(); ++i) others.emplace_back(e.claims[i].name);
            c.set("kept",winner.name);
            c.set("others",std::move(others));
        }
    }
    return true;
}

bool junctions(Network& net) {
    std::map<std::string,std::vector<ArmEnd>> arms;
    for (const auto& w : net.base.ways) {
        for (const bool start : {true,false}) {
            const auto& node = start ? w.from : w.to;
            if (!string(node)) continue;
            const auto& p = start ? w.points.front() : w.points.back();
            const auto& neighbour = start ? w.points[1] : w.points[w.points.size()-2];
            const XZ dir = p.dir ? direction(*p.dir)*(start ? 1. : -1.) : unit(neighbour.at-p.at);
            arms[node.as_string()].push_back({w.id,start,dir,start ? *p.l : *p.r,start ? *p.r : *p.l});
        }
    }
    std::vector<Estimate> estimates;
    std::vector<XZ> centres;
    for (const auto& node : net.base.nodes) {
        const auto& id = str(node,"id");
        auto& ends = arms[id];
        if (ends.size() < 2 || ends.size() > 64) return net.fail(id,"needs two to 64 arms");
        if (ends.size() == 2) continue;
        std::sort(ends.begin(),ends.end(),[](const auto& a, const auto& b){
            const auto x = angle(a.direction), y = angle(b.direction);
            return x == y ? a.id < b.id : x < y;
        });
        const XZ at = xz(get(node,"at"));
        centres.push_back(at);
        Array holds, corners;
        for (std::size_t i = 0; i < ends.size(); ++i) {
            const auto& a = ends[i];
            const auto& b = ends[(i+1)%ends.size()];
            holds.emplace_back(a.id+(a.start ? ".from" : ".to"));
            if (cross(a.direction,b.direction) < -0.01) {
                corners.push_back(corner(at,a,b));
                const double reach = 2*std::max(a.left+a.right,b.left+b.right);
                double farthest = 0;
                const auto& line = get(corners.back(),"line").as_array();
                for (const auto& p : line) farthest = std::max(farthest,length(xz(p)-at));
                estimates.push_back({net.base.areas.size(),corners.size()-1,reach,farthest+reach,{}});
            }
        }
        net.base.areas.emplace_back(Object{{"id",survey_id('k',id,0,3)},{"node",id},{"holds",std::move(holds)},
                                          {"surveyCorners",std::move(corners)}});
    }
    return match_corners(net,estimates,centres);
}

void attach(Object& extra, const Value& check) {
    for (auto& [k,v] : extra) if (k == "checks") { v.as_array().push_back(check); return; }
    extra.emplace_back("checks",Array{check});
}
}  // namespace

bool observations(Network& net, const Document* previous) {
    if (!junctions(net)) return false;
    std::map<std::string,Value> checks;
    if (previous) for (const auto& w : previous->ways) {
        const auto& measurements = field(w.extra,"checks").as_array();
        for (const auto& c : measurements) checks[str(c,"id")] = c;
    }
    for (const auto& f : net.data.features) if (f.role() == "check") {
        auto* road = target(net,f);
        const auto& against = f.attr("against").as_string();
        const auto& when = f.attr("when").as_string();
        if (!road || !bounded(f.id()) || !bounded(against,512) || !bounded(when))
            return net.fail(key(f),"needs a way, check id, reference and date");
        double m = 0, distance = 0;
        if (f.path.empty()) {
            if (!numeric(f.attr("point"),m,0,road->line.length()+0.001) || !numeric(f.attr("distance"),distance,0,1e6))
                return net.fail(key(f),"needs a point and distance");
        } else {
            if (!net.data.spend(road->way.points.size())) return net.fail(key(f),"exceeds the check work limit");
            const auto near = road->line.nearest(f.path.front());
            m = near.metre;
            distance = near.distance;
        }
        const auto id = stable(f.source->name+"/check",f.id());
        checks[id] = Object{{"id",id},{"way",key(*road->feature)},{"point",mm(m)},{"distance",mm(distance)},
                             {"against",against},{"when",when}};
    }
    std::map<std::string,Value*> areas;
    for (auto& area : net.base.areas) areas[str(area,"node")] = &area;
    for (const auto& [id,c] : checks) {
        const auto it = net.roads.find(str(c,"way"));
        if (it == net.roads.end()) continue;
        const double m = get(c,"point").as_double();
        const auto& parts = it->second.parts;
        const auto after = std::upper_bound(parts.begin(),parts.end(),m,[](double t, const auto& p){ return t < p.first; });
        if (after == parts.begin()) continue;
        auto& w = net.base.ways[std::prev(after)->second];
        attach(w.extra,c);
        const auto end = after == parts.end() ? it->second.line.length() : after->first;
        const auto& node = m-std::prev(after)->first < end-m ? w.from : w.to;
        auto area = areas.find(node.as_string());
        if (area == areas.end()) area = areas.find((&node == &w.from ? w.to : w.from).as_string());
        if (area != areas.end()) attach(area->second->as_object(),c);
    }
    return true;
}
}  // namespace jage::roads::survey

namespace jage::roads {
using namespace survey;

Array survey_review(const Document& base, const Document& hand) {
    std::set<std::string> corrected;
    for (const auto& e : hand.edits) {
        const auto& id = str(e,"on");
        const auto& set = get(e,"set");
        if (id.contains('.')) continue;
        if (e.find("drop") || set.find("corners") || set.find("surveyCorners")) corrected.insert(id);
        const auto& places = get(set,"corrected").as_array();
        for (const auto& place : places) corrected.insert(place.as_string());
    }
    for (const auto& a : hand.areas) if (a.find("corners")) {
        const auto& held = get(a,"holds").as_array();
        for (const auto& end : held) corrected.insert(end.as_string());
    }
    Array out, claims, differences, checks;
    for (const auto& a : base.areas) {
        const auto& id = str(a,"id");
        const auto& ends = get(a,"holds").as_array();
        if (corrected.contains(id) || corrected.contains(str(a,"node")) ||
            std::any_of(ends.begin(),ends.end(),[&](const Value& end){ return corrected.contains(end.as_string()); })) continue;
        Array pairs;
        const auto& corners = get(a,"surveyCorners").as_array();
        for (const auto& c : corners) {
            const auto& pair_id = str(c,"pair");
            if (corrected.contains(pair_id)) continue;
            if (str(c,"state") == "filled") pairs.emplace_back(pair_id);
            const auto& kept = str(c,"kept");
            if (!bounded(kept,257) || !bounded(pair_id,129)) continue;
            const auto& others = get(c,"others").as_array();
            for (const auto& other : others) if (string(other))
                claims.emplace_back(Object{{"type","corner"},{"on",id},{"pair",pair_id},{"line",other},{"kept",kept}});
        }
        if (!pairs.empty()) out.emplace_back(Object{{"type","corners"},{"on",id},{"pairs",std::move(pairs)}});
    }
    for (const auto& w : base.ways) if (!corrected.contains(w.id)) {
        const auto& conflicts = field(w.extra,"disagreements").as_array();
        for (auto v : conflicts) {
            Array evidence{w.id};
            for (Text key : {"side","from","to","distance","source","year","other","otherYear"})
                evidence.push_back(get(v,key));
            const auto key = survey_id('k',core::json::write(evidence),0,4);
            if (corrected.contains(key)) continue;
            v.set("id",key);
            v.set("type","disagreement");
            v.set("on",w.id);
            differences.push_back(std::move(v));
        }
        const auto& measurements = field(w.extra,"checks").as_array();
        for (auto v : measurements) if (!corrected.contains(str(v,"id"))) {
            if (!object(v)) continue;
            v.set("type","difference");
            v.set("on",w.id);
            checks.push_back(std::move(v));
        }
    }
    const auto order = [](const Value& a, const Value& b) {
        const double x = get(a,"distance").as_double(), y = get(b,"distance").as_double();
        if (x != y) return x > y;
        if (str(a,"on") != str(b,"on")) return str(a,"on") < str(b,"on");
        return str(a,"id") < str(b,"id");
    };
    std::sort(out.begin(),out.end(),order);
    std::stable_sort(differences.begin(),differences.end(),order);
    std::sort(checks.begin(),checks.end(),order);
    for (auto& v : claims) out.push_back(std::move(v));
    for (auto& v : differences) out.push_back(std::move(v));
    for (auto& v : checks) out.push_back(std::move(v));
    return out;
}
}  // namespace jage::roads
