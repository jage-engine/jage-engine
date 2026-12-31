#include "barrier_detail.hpp"

#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"

namespace jage::roads {
void detail::barrier_field(const Fields& f, Object* extra) {
    const auto* v = f.v.find("barrier");
    if (!v) return;
    if (!object(*v)) { f.bad("barrier","an object"); return; }
    if (extra) extra->emplace_back("barrier",*v);
    const Fields b{*v,f.id,f.problems,"barrier."};
    b.unknown({"kind","side","upper","height","width","depth","spacing","course","cap","railHeight",
               "piers","stepped","railing","pickets","wire","gates","blocksFigures","blocksShots","hides","openings"});
    b.choice("kind",{"wall","fence","guard-rail","railing","hedge"},!extra);
    b.choice("side",{"left","right"});
    if (v->find("upper")) b.expect("upper",identifier(str(*v,"upper")) && str(*v,"upper") != f.id,"another way id or ground");
    b.range("height",0,100);
    b.range("width",0.06,5);
    b.range("depth",0.01,5);
    b.range("spacing",0.25,10);
    b.range("course",0.05,1);
    b.range("cap",0.01,1);
    b.range("railHeight",0.4,3);
    for (Text key : {"piers","stepped","railing","pickets","wire","gates","blocksFigures","blocksShots","hides"})
        if (v->find(key)) b.expect(key,get(*v,key).type() == Type::Bool,"true or false");
    if (const auto* cuts = v->find("openings")) {
        b.expect("openings",array(*cuts) && cuts->as_array().size() <= 4096,"at most 4096 openings");
        for (const auto& cut : cuts->as_array()) {
            const Fields c{cut,f.id,f.problems,"barrier.openings."};
            c.unknown({"at","width","gate"});
            c.range("at",0,1e8,true);
            c.range("width",0.1,100,true);
            if (cut.find("gate")) c.expect("gate",get(cut,"gate").type() == Type::Bool,"true or false");
        }
    }
}

namespace barrier {
namespace {
constexpr double epsilon = 1e-6;
constexpr std::size_t limit = 200000;
bool barrier_kind(Text name) { return one(name,{"wall","fence","guard-rail","railing","hedge"}); }
const Value& settings(const Object& extra) {
    for (const auto& [key,v] : extra) if (key == "barrier") return v;
    static const Value empty;
    return empty;
}

bool profile(Style& s, const Kind* way, const Value& item, Kinds kinds) {
    const Value empty;
    const auto& base = way ? settings(way->extra) : empty;
    s.kind = str(item,"kind");
    if (s.kind.empty()) s.kind = str(base,"kind");
    if (s.kind.empty() && way) s.kind = way->name;
    if (!barrier_kind(s.kind)) return false;
    const Kind* kind = find_kind(s.kind,kinds);
    const auto& preset = settings(kind->extra);
    const auto value = [&](Text key) -> const Value* {
        if (const auto* v = item.find(key)) return v;
        if (const auto* v = base.find(key)) return v;
        return preset.find(key);
    };
    const auto flag = [&](Text key, bool def = false) { const auto* v = value(key); return v ? v->as_bool() : def; };
    const auto metres = [&](Text key, double def) { const auto* v = value(key); return v ? v->as_double() : def; };
    if (const auto* v = value("side")) s.side = v->as_string() == "left" ? 1 : -1;
    if (const auto* v = value("upper")) s.upper = v->as_string();
    const bool wall = s.kind == "wall";
    s.railing = flag("railing");
    s.stepped = flag("stepped");
    s.piers = flag("piers");
    s.wire = flag("wire");
    s.pickets = flag("pickets",s.kind == "fence" && !s.wire);
    s.figures = flag("blocksFigures",s.kind != "hedge");
    s.shots = flag("blocksShots",wall);
    s.hides = flag("hides",wall || s.kind == "hedge");
    s.gates = flag("gates");
    const auto& strips = way && !s.side ? way->strips : kind->strips;
    if (strips.empty()) return false;
    s.width = metres("width",strips.front().width);
    s.height = metres("height",!s.upper.empty() ? 0 : s.railing ? 0.35 : strips.front().height);
    s.depth = metres("depth",s.depth);
    s.spacing = metres("spacing",s.spacing);
    s.course = metres("course",s.course);
    s.cap = metres("cap",s.cap);
    s.rail_height = metres("railHeight",s.kind == "railing" ? s.height : 1);
    if (s.kind == "railing") s.height = s.rail_height;
    return s.spacing >= 0.25 && s.spacing <= 10 && s.width >= 0.06 && s.width <= 5 && s.course >= 0.05 &&
           s.depth >= 0.01 && s.cap >= 0.01 && s.height <= 100 && (s.height >= 0.1 || (!s.upper.empty() && s.height >= 0)) &&
           (!s.railing || (wall && s.height + 0.1 < s.rail_height)) && (s.upper.empty() || (wall && s.side));
}

struct Cut {
    double start, end;
    bool gate;
};

struct Path {
    const Ground& ground;
    const Style& style;
    std::vector<Row> rows;
    std::vector<Cut> cuts;
    bool closed = false, terrain = false;

    bool add(Row r) {
        if (!std::isfinite(r.foot) || !std::isfinite(r.walk) || std::abs(r.foot) > 1e8 || std::abs(r.walk) > 1e8 ||
            length(r.a-r.b) < 0.001 || rows.size() >= limit) return false;
        if (!rows.empty()) {
            const auto& prev = rows.back();
            const auto d = r.centre()-prev.centre();
            if (!(length(d) >= 0.001) || dot(left(d),r.a-r.b) <= 0 || dot(left(d),prev.a-prev.b) <= 0) return false;
            r.m = prev.m+length(d);
        }
        rows.push_back(r);
        return true;
    }

    bool polyline(std::span<const BarrierPoint> points, bool loop) {
        closed = loop;
        auto count = points.size();
        if (count < 2 || count > limit) return false;
        if (closed && length(points.front().at-points.back().at) < epsilon) --count;
        if (closed && count < 3) return false;
        std::vector<BarrierPoint> trimmed;
        if (closed && (style.kind == "wall" || style.kind == "hedge")) {
            for (std::size_t i = 0; i < count; ++i) {
                const auto c = points[i].at;
                const auto u = points[(i+count-1)%count].at-c, v = points[(i+1)%count].at-c;
                const auto a = unit(u), b = unit(v);
                if (dot(a,b) < 0.6427876097) { trimmed.push_back(points[i]); continue; }
                const double span = length(a-b);
                if (span < epsilon) return false;
                const double cut = std::min(style.width*1.6/span,0.46*std::min(length(u),length(v)));
                const auto first = c+a*cut, last = c+b*cut;
                const auto y = [&](XZ pt) { return terrain ? ground(pt) : points[i].y; };
                trimmed.push_back({first,y(first)});
                if (style.kind == "hedge") {
                    const auto mid = (first+last)*0.5, radius = (last-first)*0.5;
                    const auto nose = unit(c-mid)*length(radius);
                    for (int j = -1; j <= 1; ++j) {
                        const double t = j*0.7071067811865476;
                        const auto arc = mid+radius*t+nose*std::sqrt(1-t*t);
                        trimmed.push_back({arc,y(arc)});
                    }
                }
                trimmed.push_back({last,y(last)});
            }
            points = trimmed;
            count = points.size();
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto c = points[i].at;
            auto in = c-points[(i+count-1)%count].at, out = points[(i+1)%count].at-c;
            if (!i && !closed) in = out;
            if (i+1 == count && !closed) out = in;
            const auto bisector = unit(left(unit(in)+unit(out)));
            const double cosine = dot(bisector,left(unit(out)));
            if (cosine < epsilon) return false;
            // Keep each mitre inside both neighbouring half runs, even at a needle point.
            const double advance = std::max(epsilon,std::abs(dot(bisector,unit(out))));
            const auto across = bisector*std::min({style.width*0.5/cosine,style.width,
                                                  0.46*std::min(length(in),length(out))/advance});
            const double y = points[i].y;
            if (!add({c+across,c-across,y,y,0,true})) return false;
        }
        return !closed || add(rows.front());
    }

    bool outline(const Array& points) {
        if (!ground || style.side) return false;
        terrain = true;
        std::vector<BarrierPoint> rim;
        for (const auto& v : points) {
            if (!coordinate(v)) return false;
            const XZ p{v.as_array()[0].as_double(),v.as_array()[1].as_double()};
            rim.push_back({p,ground(p)});
        }
        return polyline(rim,true);
    }

    bool along(const Line& line, const Line* upper, bool follows) {
        terrain = follows && !style.side;
        if (line.length() <= 0 || line.length() > limit || (style.upper == "ground" && !ground)) return false;
        const auto n = core::saturate_cast<int>(std::ceil(line.length()));
        for (int i = 0; i <= n; ++i) {
            const double m = i == n ? line.length() : line.length()*i/n;
            const auto sample = line.at(m);
            const auto normal = left(sample.direction);
            const int side = style.side;
            const auto near = sample.position+normal*(side > 0 ? sample.left : -sample.right);
            const auto centre = side ? near+normal*(side*style.width*0.5) : sample.position;
            Row r{centre+normal*(style.width*0.5),centre-normal*(style.width*0.5),sample.height,sample.height};
            if (terrain) r.foot = r.walk = ground(centre);
            if (upper) {
                const auto high = upper->at(upper->nearest(near).metre);
                const auto axis = left(high.direction);
                const auto far = high.position+axis*(dot(near-high.position,axis) > 0 ? high.left : -high.right);
                if (dot(far-near,normal)*side < 0.01 || length(far-near) > 100) return false;
                (side > 0 ? r.a : r.b) = far;
                r.walk = high.height;
            } else if (style.upper == "ground") r.walk = ground(side > 0 ? r.a : r.b);
            if (!add(r)) return false;
            if (!side) rows.back().m = m;
        }
        closed = length(rows.front().centre()-rows.back().centre()) < epsilon;
        if (closed) {
            const double m = rows.back().m;
            rows.back() = rows.front();
            rows.back().m = m;
        }
        return true;
    }

    Row sample(double m) const {
        auto it = std::lower_bound(rows.begin()+1,rows.end(),m,[](const Row& row, double d) { return row.m < d; });
        if (it == rows.end()) return rows.back();
        const auto& prev = *(it-1);
        auto r = between(prev,*it,(m-prev.m)/(it->m-prev.m));
        if (terrain) r.walk = r.foot = ground(r.centre());
        return r;
    }

    void cut(double at, double width, bool gate) {
        const double total = rows.back().m, a = at-width*0.5, b = at+width*0.5;
        if (closed && a < 0) cuts.push_back({std::max(0.0,total+a),total,gate});
        if (closed && b > total) cuts.push_back({0,std::min(b-total,total),gate});
        cuts.push_back({std::max(0.0,a),std::min(total,b),gate});
    }

    bool cross_way(XZ from, XZ to, double width, double h0, double h1, bool always, std::size_t& budget) {
        if (budget < rows.size()) return false;
        budget -= rows.size();
        const auto d = to-from;
        const double n = length(d);
        if (n < epsilon) return true;
        for (std::size_t i = 1; i < rows.size(); ++i) {
            const auto& a = rows[i-1];
            const auto& b = rows[i];
            const auto delta = b.centre()-a.centre(), off = from-a.centre();
            const double det = cross(delta,d);
            const double sine = std::abs(det)/(length(delta)*n);
            if (sine < 0.01) continue;
            const double t = cross(off,d)/det, u = cross(off,delta)/det;
            const double reach = 0.5*mix(length(a.a-a.b),length(b.a-b.b),std::clamp(t,0.0,1.0))/(sine*n);
            if (t < -epsilon || t > 1+epsilon || u < -reach || u > 1+reach) continue;
            const Row r = between(a,b,std::clamp(t,0.0,1.0));
            const double y = mix(h0,h1,std::clamp(u,0.0,1.0));
            if (!always && (y < r.foot-0.35 || y > r.walk+0.35)) continue;
            cut(r.m,width/sine,style.gates);
            if (cuts.size() > limit) return false;
        }
        return true;
    }

    bool openings(const Value& config, const std::string& id, const Document& d, Kinds kinds, const Lines& lines,
                  std::size_t& budget) {
        const auto& manual = get(config,"openings").as_array();
        for (const auto& cut_value : manual) {
            const double at = get(cut_value,"at").as_double(), width = get(cut_value,"width").as_double();
            if (!(at >= 0 && at <= rows.back().m+epsilon && width >= 0.1 && width <= 100)) return false;
            cut(std::min(at,rows.back().m),width,get(cut_value,"gate").as_bool());
        }
        for (const auto& c : d.crossings) {
            const auto& p = get(c,"line").as_array();
            for (std::size_t i = 1; i < p.size(); ++i) {
                const auto& a = p[i-1].as_array();
                const auto& b = p[i].as_array();
                if (a.size() != 2 || b.size() != 2 || !cross_way({a[0].as_double(),a[1].as_double()},
                    {b[0].as_double(),b[1].as_double()},get(c,"width").as_double(),0,0,true,budget)) return false;
            }
        }
        if (budget < d.ways.size()) return false;
        budget -= d.ways.size();
        for (const auto& other : d.ways) {
            if (other.id == id || other.id == style.upper || barrier_kind(other.kind)) continue;
            const auto* kind = find_kind(other.kind,kinds);
            if (!kind || std::none_of(kind->strips.begin(),kind->strips.end(),[](const Strip& s) {
                return one(s.type,{"lane","pavement","track"}) && s.use != "rail";
            })) continue;
            const auto found = lines.find(other.id);
            if (found == lines.end()) return false;
            const auto& line = found->second;
            auto prev = line.at(0);
            for (double m = 0; m < line.length();) {
                m = std::min(line.length(),m+1);
                const auto next = line.at(m);
                if (!cross_way(prev.position,next.position,0.5*(prev.left+prev.right+next.left+next.right),
                               prev.height,next.height,false,budget)) return false;
                prev = next;
            }
        }
        std::sort(cuts.begin(),cuts.end(),[](Cut a, Cut b) { return a.start < b.start; });
        std::size_t count = 0;
        for (auto c : cuts) {
            if (count && c.start <= cuts[count-1].end+epsilon) {
                cuts[count-1].end = std::max(c.end,cuts[count-1].end);
                cuts[count-1].gate |= c.gate;
            } else cuts[count++] = c;
        }
        cuts.resize(count);
        return true;
    }

    bool build(Builder& builder, const std::string& id) const {
        std::vector<double> marks{0,rows.back().m};
        for (const auto& c : cuts) {
            marks.push_back(c.start);
            marks.push_back(c.end);
        }
        for (std::size_t i = 1; i < rows.size(); ++i) {
            const Row& a = rows[i-1];
            const Row& b = rows[i];
            if (b.joint) marks.push_back(b.m);
            if (style.upper.empty()) continue;
            const double h0 = a.walk-a.foot, h1 = b.walk-b.foot;
            for (double height : {0.0,0.5}) {
                if (h0 != h1 && height >= std::min(h0,h1) && height <= std::max(h0,h1))
                    marks.push_back(mix(a.m,b.m,(height-h0)/(h1-h0)));
            }
        }
        std::sort(marks.begin(),marks.end());
        marks.erase(std::unique(marks.begin(),marks.end(),[](double a, double b) { return b-a < epsilon; }),marks.end());
        std::vector<Panel> panels;
        std::size_t ci = 0;
        std::uint32_t gate = 0, seam_gate = 0;
        const double total = rows.back().m;
        const bool around = closed && cuts.size() > 1 && cuts.front().start == 0 && cuts.back().end == total &&
                            cuts.front().gate && cuts.back().gate;
        for (std::size_t i = 1; i < marks.size(); ++i) {
            const double a = marks[i-1], b = marks[i], mid = (a+b)*0.5;
            while (ci < cuts.size() && cuts[ci].end <= mid) { ++ci; gate = 0; }
            const auto centre = sample(mid);
            const double rise = centre.walk-centre.foot;
            if (!style.upper.empty() && rise <= 0) continue;
            if (ci < cuts.size() && cuts[ci].start < mid) {
                const auto& c = cuts[ci];
                if (!c.gate) continue;
                if (around && ci+1 == cuts.size()) gate = seam_gate;
                if (!gate) {
                    const bool seam = around && !ci;
                    const Row hinge = sample(seam ? cuts.back().start : c.start);
                    const double width = c.end-c.start+(seam ? total-cuts.back().start : 0);
                    builder.out.gates.push_back({id,{hinge.centre(),hinge.foot},width});
                    gate = static_cast<std::uint32_t>(builder.out.gates.size());
                    if (seam) seam_gate = gate;
                }
            }
            const int count = gate ? 1 : core::saturate_cast<int>(std::ceil((b-a)/style.spacing));
            if (count < 1 || count > static_cast<int>(limit)) return false;
            for (int j = 0; j < count; ++j) {
                const auto first = sample(mix(a,b,static_cast<double>(j)/count));
                const auto last = sample(mix(a,b,static_cast<double>(j+1)/count));
                const bool stepped = style.stepped && !gate;
                const double high = std::max(first.walk,last.walk)+style.height;
                const double level = std::ceil((high-epsilon)/style.course)*style.course;
                const double height = gate ? std::max(0.8,style.height) : style.height;
                const double top0 = stepped ? level : first.walk+height;
                const double top1 = stepped ? level : last.walk+height;
                if (!std::isfinite(top0+top1+first.foot+last.foot) || std::abs(top0)+std::abs(top1) > 3e8) return false;
                const bool rail = !gate && (style.railing || (!style.upper.empty() && rise >= 0.5));
                if (rail && std::max(top0-first.walk,top1-last.walk)+0.08 >= style.rail_height) return false;
                if (panels.size() >= limit || builder.out.spans.size()+panels.size() >= limit) return false;
                panels.push_back({first,last,top0,top1,rail,false,false,gate});
            }
        }
        if (panels.empty()) return true;
        for (std::size_t i = 0; i < panels.size(); ++i) {
            auto& p = panels[i];
            auto& prev = panels[(i+panels.size()-1)%panels.size()];
            const bool connect = i ? p.a.m == prev.b.m : closed && p.a.m == 0 && prev.b.m == total;
            p.start = prev.end = !connect || prev.gate != p.gate;
        }
        builder.draw(style,panels);
        return !builder.full;
    }
};
}  // namespace
}  // namespace barrier

bool build_barriers(const Document& d, Kinds kinds, const Ground& ground, Barriers& out, Problems& problems, bool meshes) {
    using namespace barrier;
    JAGE_PROFILE_ZONE("roads.barriers","roads");
    const auto before = problems.size();
    const auto lines = build_lines(d,kinds,ground,problems);
    if (failed(problems,before)) return false;
    Barriers built;
    Builder builder{built,meshes};
    std::size_t budget = 10000000;
    const auto fail = [&](const std::string& id, const char* message) {
        problems.push_back({id,"barrier",id+".barrier "+message+"."});
        return false;
    };
    const auto finish = [&](Path& path, const Value& value, const std::string& id) {
        if (!path.openings(value,id,d,kinds,lines,budget)) return fail(id,"needs openings on the line within the crossing limit");
        if (!path.build(builder,id)) return fail(id,"exceeds the mesh limits or leaves no room for its railing");
        return true;
    };
    for (const auto& way : d.ways) {
        const auto* kind = find_kind(way.kind,kinds);
        const auto& value = settings(way.extra);
        if (!kind || (!barrier_kind(way.kind) && value.is_null() && settings(kind->extra).is_null())) continue;
        Style style;
        if (!profile(style,kind,value,kinds) || (!barrier_kind(way.kind) && !style.side && settings(kind->extra).is_null()))
            return fail(way.id,"needs a barrier kind, a side on a road and valid dimensions");
        const auto it = lines.find(way.id);
        const auto high = lines.find(style.upper);
        if (!style.upper.empty() && style.upper != "ground" && high == lines.end()) return fail(way.id,"needs an existing upper way");
        const auto follows = way.from.is_null() && way.to.is_null() &&
            std::all_of(way.points.begin(),way.points.end(),[](const Point& p) { return !p.y && !p.lift; });
        Path path{ground,style,{},{}};
        if ((follows && !ground) || it == lines.end() || !path.along(it->second,high == lines.end() ? nullptr : &high->second,follows))
            return fail(way.id,"needs a continuous edge with the upper way across from it");
        const auto& base = settings(kind->extra);
        const auto& preset = settings(find_kind(style.kind,kinds)->extra);
        const auto& cuts = value.find("openings") ? value : base.find("openings") ? base : preset;
        if (!finish(path,cuts,way.id)) return false;
    }
    for (const auto& field : d.fields) {
        const auto* value = field.find("barrier");
        if (!value) continue;
        const auto& id = str(field,"id");
        Style style;
        if (!profile(style,nullptr,*value,kinds)) return fail(id,"needs a barrier kind and valid dimensions");
        Path path{ground,style,{},{}};
        if (!path.outline(get(field,"line").as_array())) return fail(id,"needs a simple outline on sampled ground");
        const auto& preset = settings(find_kind(style.kind,kinds)->extra);
        if (!finish(path,value->find("openings") ? *value : preset,id)) return false;
    }
    out = std::move(built);
    return true;
}

bool build_barriers(std::span<const BarrierPoint> rim, std::string_view kind, Barriers& out, Problems& problems, bool meshes) {
    using namespace barrier;
    if (kind == "none") { out = {}; return true; }
    Style style;
    Ground ground;
    Path path{ground,style,{},{}};
    Barriers built;
    Builder builder{built,meshes};
    const bool loop = rim.size() > 2 && length(rim.front().at-rim.back().at) < epsilon &&
                      std::abs(rim.front().y-rim.back().y) < epsilon;
    if (!barrier_kind(kind) || !profile(style,find_kind(kind),{}, {}) || !path.polyline(rim,loop) || !path.build(builder,"rim")) {
        problems.push_back({"rim","barrier","The rim needs a barrier kind and a continuous line within the mesh limits."});
        return false;
    }
    out = std::move(built);
    return true;
}

bool Barriers::blocks(BarrierPoint from, BarrierPoint to, BarrierTest test, std::span<const double> angles) const noexcept {
    using namespace barrier;
    for (const auto& span : spans) {
        if (!(span.mask & static_cast<std::uint8_t>(test))) continue;
        auto a = from, b = to;
        if (span.part && span.part <= angles.size() && span.part <= gates.size()) {
            double sn = 0, cs = 0;
            core::detmath::sincos(angles[span.part-1],sn,cs);
            const auto pivot = gates[span.part-1].pivot.at;
            const auto local = [&](XZ p) { return pivot+(p-pivot)*cs-left(p-pivot)*sn; };
            a.at = local(a.at);
            b.at = local(b.at);
        }
        const auto& f = span.from;
        const auto& t = span.to;
        double lo = 0, hi = 1;
        const auto clip = [&](double u, double v) {
            if (u < 0 && v < 0) return false;
            if (u < 0) lo = std::max(lo,u/(u-v));
            if (v < 0) hi = std::min(hi,u/(u-v));
            return lo <= hi;
        };
        const auto side = [&](XZ p, XZ q) { return clip(cross(q-p,a.at-p),cross(q-p,b.at-p)); };
        if (!side(f.left,t.left) || !side(t.left,t.right) || !side(t.right,f.right) || !side(f.right,f.left)) continue;
        // A mitre has two different cap planes. The underside uses the opposite diagonal.
        const auto bounds = std::pair{lo,hi};
        const auto plane = [&](const BarrierEnd& r, XZ tip, double h, double other, double sign) {
            const auto edge = r.right-r.left;
            const double den = cross(edge,tip-r.left);
            const auto gap = [&](BarrierPoint p) {
                return sign*(p.y-h-(other-h)*(cross(edge,p.at-r.left)/den));
            };
            return den != 0 && clip(gap(a),gap(b));
        };
        for (bool near_top : {false,true}) for (bool near_bottom : {false,true}) {
            lo = bounds.first;
            hi = bounds.second;
            if (!(near_top ? side(f.left,t.right) && plane(f,t.right,f.top,t.top,-1)
                           : side(t.right,f.left) && plane(t,f.left,t.top,f.top,-1))) continue;
            if (near_bottom ? side(t.left,f.right) && plane(f,t.left,f.bottom,t.bottom,1)
                            : side(f.right,t.left) && plane(t,f.right,t.bottom,f.bottom,1)) return true;
        }
    }
    return false;
}

std::uint64_t Barriers::held_bytes() const noexcept {
    auto bytes = sizeof(*this)+core::held_bytes(spans)+core::held_bytes(posts)+core::held_bytes(gates);
    for (const auto& gate : gates) bytes += core::held_bytes(gate.owner);
    for (const auto& item : draws)
        bytes += sizeof(item)+core::held_bytes(item.second.indices)+core::held_bytes(item.second.vertices);
    return bytes;
}
}  // namespace jage::roads
