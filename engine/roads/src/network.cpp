#include "street_work.hpp"
#include "jage/roads/line.hpp"
#include "jage/roads/railway.hpp"

#include "jage/core/detmath.hpp"

#include <set>
#include <unordered_map>
#include <unordered_set>

namespace jage::roads {
using namespace detail;
namespace {

struct Network {
    std::unordered_map<Text, const Value*> nodes;
    std::unordered_map<Text, const Way*> ways;
    std::unordered_map<Text, std::vector<const Way*>> children;
    std::vector<const Way*> order;
    std::unordered_set<Text> invalid;

    explicit Network(const Document& d, Problems& problems) {
        for (const auto& n : d.nodes) nodes.emplace(str(n,"id"), &n);
        for (const Way& w : d.ways) ways.emplace(w.id, &w);
        std::unordered_map<Text, int> pending;
        for (const Way& w : d.ways) {
            int parents = 0;
            for (const auto& [key,config] : w.extra) {
                if (key != "barrier" || !config.find("upper")) continue;
                const auto& id = str(config,"upper");
                if (id == "ground" || !d.base.empty() || (id != w.id && ways.contains(id))) continue;
                Fields{config,w.id,problems,"barrier."}.bad("upper","another way or ground");
                invalid.insert(w.id);
            }
            for (const auto* e : {&w.from, &w.to}) {
                const Text field = e == &w.from ? "from" : "to";
                const auto reject = [&](Text suffix, Text expected) {
                    const std::string path = std::string(field) + std::string(suffix);
                    const Value row(Object{{path, *e}});
                    Fields{row, w.id, problems}.bad(path, expected);
                    invalid.insert(w.id);
                };
                if (string(*e) && d.base.empty() && !nodes.contains(e->as_string())) reject("", "an existing node");
                if (!object(*e) || e->find("model")) continue;
                const Text other = str(*e,"on");
                if (other == w.id) { reject(".on", "a different way"); continue; }
                const auto it = ways.find(other);
                if (it == ways.end()) {
                    if (d.base.empty()) reject(".on", "an existing way");
                    continue;
                }
                if (!point(*it->second, str(*e,"at"))) reject(".at", "a point of the attached way");
                children[other].push_back(&w);
                ++parents;
            }
            pending[w.id] = parents;
            if (parents == 0) order.push_back(&w);
        }
        for (std::size_t i = 0; i < order.size(); ++i) {
            const Way& parent = *order[i];
            for (const auto* child : children[parent.id]) {
                if (invalid.contains(parent.id) && invalid.insert(child->id).second)
                    problems.push_back({child->id, "on", child->id + ".on needs a valid way instead of " + parent.id + "."});
                if (--pending[child->id] == 0) order.push_back(child);
            }
        }
        for (const Way& w : d.ways) if (pending[w.id]) {
            invalid.insert(w.id);
            problems.push_back({w.id,"on",w.id + ".on depends on an attachment loop and needs an independent end."});
        }
    }

    static bool point(const Way& w, Text text) {
        const auto place = parse_place(text);
        return place && std::any_of(w.points.begin(), w.points.end(), [&](const Point& p) { return p.id == place->point; });
    }

    bool resolve(Way& w, bool start, const Lines& lines, Kinds kinds, Problems& problems) const {
        const auto& end = start ? w.from : w.to;
        if (end.is_null() || end.find("model")) return true;
        Point anchor;
        anchor.id = start ? ".from" : ".to";
        if (string(end)) {
            const auto it = nodes.find(end.as_string());
            if (it == nodes.end()) return false;
            const auto& n = *it->second;
            const auto& at = get(n,"at").as_array();
            if (at.size() != 2) return false;
            anchor.at = {at[0].as_double(), at[1].as_double()};
            if (const auto* y = n.find("y")) anchor.y = y->as_double();
            if (const auto* lift = n.find("lift")) anchor.lift = lift->as_double();
        } else {
            const auto it = lines.find(str(end,"on"));
            const auto place = parse_place(str(end,"at"));
            if (it == lines.end() || !place) return false;
            const auto m = it->second.metres(*place);
            if (!m) return false;
            const auto s = it->second.at(*m);
            const auto& side = str(end,"side");
            const double offset = side == "left" ? s.left : side == "right" ? -s.right : 0;
            anchor.at = {s.position.x + offset * s.direction.z, s.position.z - offset * s.direction.x};
            anchor.y = s.height;
            const auto rail = [&](const Way& way) {
                const auto* kind = find_kind(way.kind,kinds);
                return kind && std::any_of(kind->strips.begin(),kind->strips.end(),[](const Strip& strip) {
                    return strip.type == "track" && strip.use == "rail";
                });
            };
            if (rail(w) && rail(*ways.at(it->first)) && !w.points.empty()) {
                for (std::size_t j = 0; j < w.points.size(); ++j) {
                    const auto p = w.points[start ? j : w.points.size()-1-j].at;
                    const double x = p.x-anchor.at.x, z = p.z-anchor.at.z;
                    if (std::abs(x)+std::abs(z) < 1e-8) continue;
                    const double sign = (x*s.direction.x+z*s.direction.z < 0) == start ? -1 : 1;
                    anchor.dir = core::detmath::atan2(sign*s.direction.x,sign*s.direction.z)*57.29577951308232;
                    break;
                }
            }
        }
        if (!w.points.empty()) {
            auto& tip = start ? w.points.front() : w.points.back();
            if (std::abs(tip.at.x-anchor.at.x) < 1e-8 && std::abs(tip.at.z-anchor.at.z) < 1e-8) {
                if (anchor.y && tip.y && *anchor.y != *tip.y) {
                    problems.push_back({tip.id, "y", tip.id + ".y must match the height of the attached end."});
                    return false;
                }
                if (!tip.dir) tip.dir = anchor.dir;
                if (!tip.y && !tip.lift) { tip.y = anchor.y; tip.lift = anchor.lift; }
                return true;
            }
        }
        if (start) w.points.insert(w.points.begin(), anchor);
        else w.points.push_back(anchor);
        return true;
    }
};

std::vector<std::string> derive(Lines& lines, Text changed, const Document& d, Kinds kinds, const Ground& ground, Problems& problems) {
    Network net(d, problems);
    std::vector<std::string> affected;
    const std::string requested(changed);
    changed = requested;
    std::unordered_set<Text> selected{changed};
    std::erase_if(lines,[&](const auto& entry) {
        return !net.ways.contains(entry.first) || net.invalid.contains(entry.first);
    });
    for (const Way* source : net.order) {
        const auto& id = source->id;
        if (!changed.empty() && !selected.contains(id)) continue;
        for (auto* child : net.children[id]) selected.insert(child->id);
        if (!changed.empty() && changed != id) affected.push_back(id);
        lines.erase(id);
        if (net.invalid.contains(id)) continue;
        const Kind* kind = find_kind(source->kind,kinds);
        if (!kind) {
            problems.push_back({id,"kind",id + ".kind needs a known way kind instead of " + source->kind + "."});
            continue;
        }
        Way way = *source;
        const auto first = problems.size();
        const auto name_track = [&] {
            if (first == problems.size() || !railway_kind(kind)) return;
            for (auto i = first; i < problems.size(); ++i) {
                auto& issue = problems[i];
                if (issue.item == id) continue;
                issue.sentence = id+"."+issue.sentence;
                issue.item = id;
            }
        };
        if (!net.resolve(way,true,lines,kinds,problems) || !net.resolve(way,false,lines,kinds,problems)) {
            name_track();
            problems.push_back({id,"on",id + ".on needs a resolved attachment."});
            continue;
        }
        Line line = Line::build(way,*kind,ground,problems);
        name_track();
        if (line.length() > 0) lines.emplace(id,std::move(line));
    }
    return affected;
}
}  // namespace

void detail::references(Document& d, Problems& problems) {
    const Network net(d, problems);
    const auto exists = [&](Text id) { return (!d.base.empty() || net.ways.contains(id)) && !net.invalid.contains(id); };
    const auto invalid = [&](const Value& v, bool row) {
        const auto& item = row ? get(v,"row") : v;
        const Fields f{item,str(v,"id"),problems,row ? "row." : ""};
        const auto& on = str(item,"on");
        if (!exists(on)) { f.bad("on", "an existing way"); return true; }
        const auto it = net.ways.find(on);
        if (it == net.ways.end()) return false;
        bool bad = false;
        for (Text key : {"from","to"}) if (item.find(key) && !Network::point(*it->second,str(item,key))) {
            f.bad(key,"a point of the named way");
            bad = true;
        }
        return bad;
    };
    std::erase_if(d.stretches,[&](const Value& v) { return invalid(v,false); });
    std::erase_if(d.things,[&](const Value& v) { return v.find("row") && invalid(v,true); });
    std::set<std::string> rows;
    for (const auto& v : d.things) if (v.find("row")) rows.insert(str(v,"id"));
    std::erase_if(d.things,[&](const Value& v) {
        const auto& part = str(v,"part");
        if (part.empty() || !d.base.empty() || rows.contains(part.substr(0,part.find('/')))) return false;
        Fields{v,str(v,"id"),problems}.bad("part","an existing row and /number");
        return true;
    });
    std::erase_if(d.areas,[&](const Value& v) {
        const Fields f{v,str(v,"id"),problems};
        const auto before = problems.size();
        for (Text key : {"holds","waits"}) {
            const auto& refs = get(v,key).as_array();
            for (const auto& value : refs) {
                const Text ref = value.as_string();
                if (!exists(ref.substr(0,ref.find('.')))) { f.bad(key,"existing ways"); break; }
            }
        }
        const auto& corners = get(v,"corners").as_object();
        for (const auto& pair : corners) {
            const Text name = pair.first;
            const auto pos = name.find('|');
            if (!exists(name.substr(0,pos)) || !exists(name.substr(pos+1))) { f.bad("corners","pairs of existing ways"); break; }
        }
        return problems.size() != before;
    });
    // The string views in the graph borrow the ways.
    std::vector<bool> drop;
    for (const auto& w : d.ways) drop.push_back(net.invalid.contains(w.id));
    std::size_t i = 0;
    std::erase_if(d.ways,[&](const Way&) { return static_cast<bool>(drop[i++]); });
}

namespace detail {
namespace {
double distance(const Value& v, Text name, double fallback) {
    const auto* x = v.find(name);
    return x ? x->as_double() : fallback;
}

// Clip the kerb chord to the rectangular footprint of one crossing segment.
bool intersects(XZ first, XZ last, XZ a, XZ b, double half) {
    const double x = b.x - a.x, z = b.z - a.z, len = core::detmath::hypot(x,z);
    double lo = 0, hi = 1;
    const auto clip = [&](double u, double v, double low, double high) {
        const double start = (first.x-a.x)*u + (first.z-a.z)*v;
        const double span = (last.x-first.x)*u + (last.z-first.z)*v;
        if (span == 0) return start >= low && start <= high;
        const double p = (low-start)/span, q = (high-start)/span;
        lo = std::max(lo,std::min(p,q));
        hi = std::min(hi,std::max(p,q));
        return lo <= hi;
    };
    return clip(x,z,0,len*len) && clip(z,-x,-half*len,half*len);
}
}  // namespace

struct KerbPath {
    std::vector<std::pair<XZ,XZ>> chords;

    bool trace(const Line& line, double from, double to, bool left, std::size_t& budget) {
        const auto offset = [left](const Sample& s) { return left ? s.left : -s.right; };
        const auto edge = [&](double m) {
            const Sample s = line.at(m);
            return XZ{s.position.x + s.direction.z * offset(s),s.position.z - s.direction.x * offset(s)};
        };
        for (const auto& p : line.pieces_) {
            if (p.metre > to) break;
            const double a = std::max(p.metre,from), b = std::min(p.metre + p.length,to);
            if (b < a) continue;
            const double l = b-a, k = p.bend;
            const double u = offset(line.at(a)), v = offset(line.at(b));
            // The offset is linear on a piece. Bound chord error by max acceleration times step squared over eight.
            const double change = std::abs(k)*l*(l*std::max(std::abs(1-k*u),std::abs(1-k*v)) + 2*std::abs(v-u));
            const double steps = std::max(1.0,std::ceil(std::sqrt(change/0.002)));
            if (steps > static_cast<double>(budget) || steps > 1000000.0) return false;
            const auto count = static_cast<std::size_t>(steps);
            budget -= count;
            XZ start = edge(a);
            for (std::size_t i = 1; i <= count; ++i) {
                const XZ end = edge(a + l * (static_cast<double>(i) / steps));
                chords.emplace_back(start,end);
                start = end;
            }
        }
        return true;
    }

    bool touches(const Crossing& crossing, std::size_t& budget) const {
        const auto& points = crossing.line;
        const double half = crossing.width*0.5;
        for (std::size_t i = 1; i < points.size(); ++i) {
            const auto a = points[i-1], b = points[i];
            for (const auto& [first,last] : chords) {
                if (!budget) return false;
                --budget;
                if (intersects(first,last,a,b,half)) return true;
            }
        }
        return false;
    }
};

void check_features(const Document& d, Kinds kinds, Problems& problems, const ModelLookup& present) {
    for (const auto& way : d.ways) for (const auto* end : {&way.from,&way.to}) {
        if (!end->find("model")) continue;
        const auto& model = str(*end,"model");
        const auto& edge = str(*end,"edge");
        if (present && present(model,edge)) continue;
        const std::string field = end == &way.from ? "from" : "to";
        problems.push_back({way.id,field,way.id + "." + field + " model " + model + " edge " + edge +
            (present ? " is missing" : " has no scene to check against") +
            (end->find("points") ? ", keeping its saved row." : ", keeping its way tip."),Level::warning});
    }
    if (std::any_of(d.ways.begin(),d.ways.end(),[&](const Way& way) { return railway_kind(find_kind(way.kind,kinds)); })) {
        Railway railway;
        if (build_railway(d,kinds,[](XZ) { return 0.; },railway,problems)) {
            for (const auto& service : railway.services) {
                RailRoute route;
                railway.route(service,route,problems);
            }
        }
    }
    const auto feature = [](const Value& s) { return s.find("kerb") || s.find("strip"); };
    if (std::none_of(d.stretches.begin(),d.stretches.end(),feature)) return;
    Document plan = d;
    for (auto& w : plan.ways) for (auto& p : w.points) { p.y = 0; p.lift.reset(); }
    for (auto& n : plan.nodes) { n.set("y",0); n.erase("lift"); }
    const auto lines = build_lines(plan,kinds,{},problems);
    const auto resolved = d.crossings.empty() ? street::Profiles{} : street::profiles(d,kinds,lines,problems);
    std::size_t budget = 10000000, reports = 0;
    for (const auto& stretch : d.stretches) {
        if (!feature(stretch)) continue;
        const auto it = lines.find(str(stretch,"on"));
        if (it == lines.end()) continue;
        const auto& line = it->second;
        const auto a = parse_place(str(stretch,"from")), b = parse_place(str(stretch,"to"));
        if (!a || !b) continue;
        const auto from = line.metres(*a), to = line.metres(*b);
        if (!from || !to) continue;
        const auto& id = str(stretch,"id");
        const Fields f{stretch,id,problems};
        if (*from < 0 || *from > line.length()) f.bad("from","a place on the way");
        if (*to < *from || *to > line.length() || (stretch.find("strip") && *from == *to)) {
            f.bad("to",stretch.find("strip") ? "a place after from on the way" : "a place at or after from on the way");
            continue;
        }
        const auto* kerb = stretch.find("kerb");
        if (!kerb || d.crossings.empty() || *from < 0) continue;
        KerbPath path;
        if (!path.trace(line,*from,*to,str(*kerb,"side") == "left",budget)) budget = 0;
        const auto profile = resolved.by_way.find(it->first);
        if (profile == resolved.by_way.end()) continue;
        const double drive = distance(*kerb,"height",profile->second.at(*from).low);
        for (const auto& crossing : resolved.crossings) {
            if (!budget) break;
            if (!path.touches(crossing,budget)) continue;
            if (++reports > 65536) {
                f.bad("kerb","at most 65536 places where low kerbs overlap crossings in a file");
                return;
            }
            const double winner = std::min(crossing.kerb,drive);
            problems.push_back({id,"kerb",id + ".kerb overlaps crossing " + crossing.id +
                ", using the lower height of " + decimal(winner) + " m.",Level::info});
        }
        if (!budget) {
            f.bad("kerb","a check within ten million segment comparisons");
            return;
        }
    }
}
}  // namespace detail

Lines build_lines(const Document& document, Kinds kinds, const Ground& ground, Problems& problems) {
    Lines lines;
    derive(lines,{},document,kinds,ground,problems);
    return lines;
}

std::vector<std::string> rebuild(Lines& lines, Text way, const Document& document,
                                 Kinds kinds, const Ground& ground, Problems& problems) {
    return derive(lines,way,document,kinds,ground,problems);
}
}  // namespace jage::roads
