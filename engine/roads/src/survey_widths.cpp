#include "survey_data.hpp"

#include <tuple>

namespace jage::roads::survey {
namespace {
bool add_kerb(Network& net, const Feature& row, Road& road) {
    auto& data = net.data;
    const auto& side = row.attr("side").as_string();
    if (!side.empty() && !one(side,{"left","right"})) return net.fail(key(row),"needs left or right");
    if (row.role() == "width") {
        double m = 0, half = 0;
        if (side.empty() || !numeric(row.attr("point"),m,0,road.line.length()+0.001) ||
            !numeric(row.attr("half"),half,0.001,10000)) return net.fail(key(row),"needs point, side and half width");
        m = std::min(m,road.line.length());
        const auto* source = row.source;
        const auto& name = row.attr("source").as_string();
        const auto& state = row.attr("state").as_string();
        int year = source->year;
        if (!name.empty()) {
            const auto it = std::find_if(data.sources.begin(),data.sources.end(),[&](const Source& s){ return s.name == name; });
            if (it == data.sources.end()) return net.fail(name,"has no licence in the table");
            source = &*it;
            year = source->year;
        }
        if (!row.attr("year").is_null() && !integer(row.attr("year"),year,1,9999)) return net.fail(name,"needs a year");
        if (!state.empty() && !one(state,{"filled","measured"})) return net.fail(name,"needs measured or filled");
        const bool measured = state == "measured" && !name.empty() && !row.attr("year").is_null();
        road.sides[side == "left" ? 0 : 1].push_back({mm(m),-1,mm(half),mm(half),source,year,measured,row.source->name});
        return true;
    }
    if (!data.spend(row.path.size()*road.way.points.size())) return net.fail(key(row),"exceeds projection work limit");
    Nearest prev;
    int index = -1;
    for (const XZ p : row.path) {
        const auto n = road.line.nearest(p);
        const int chosen = n.sideways > 0 ? 0 : 1;
        if (std::abs(n.sideways) < 0.001 || std::abs(n.sideways) > 10000 ||
            (!side.empty() && (side == "left") != (chosen == 0)) || (index != -1 && index != chosen))
            return net.fail(key(row),"needs a kerb on one side of its way");
        if (index >= 0) {
            Width w{mm(prev.metre),mm(n.metre),mm(std::abs(prev.sideways)),mm(std::abs(n.sideways)),row.source,row.source->year,true};
            if (w.to < w.from) { std::swap(w.from,w.to); std::swap(w.a,w.b); }
            if (w.to > w.from) road.sides[index].push_back(w);
        }
        index = chosen;
        prev = n;
    }
    return true;
}

bool preferred(const Width& a, const Width& b) {
    return std::tie(a.measured,a.source->priority,a.year,a.source->name) >
           std::tie(b.measured,b.source->priority,b.year,b.source->name);
}

bool resolve(Network& net, Road& road, std::vector<Width>& input, Text side) {
    const double end = mm(road.line.length()), tol = net.data.tolerance;
    const auto* origin = road.feature->source;
    if (end < 0.001) return net.fail(road.way.id,"has no length");
    std::stable_sort(input.begin(),input.end(),[](const auto& a, const auto& b){ return a.from < b.from; });
    std::map<Text,Width*> following;
    for (auto it = input.rbegin(); it != input.rend(); ++it) {
        if (it->to != -1) continue;
        auto& next = following[it->stream];
        it->to = next ? next->from : end;
        if (next && next->source == it->source && next->measured == it->measured && next->year == it->year) it->b = next->a;
        next = &*it;
    }
    std::set<double> cuts{0,end};
    for (const auto& w : input) { cuts.insert(w.from); cuts.insert(w.to); }
    std::vector<const Width*> active;
    std::vector<Width> output;
    std::size_t cursor = 0;
    std::map<std::pair<Text,Text>,std::size_t> last;
    double low = 0, high = 0;
    for (auto it = cuts.begin(); it != cuts.end() && *it < end; ++it) {
        const double a = *it, b = *std::next(it);
        std::erase_if(active,[&](const Width* w){ return w->to <= a; });
        while (cursor < input.size() && input[cursor].from <= a) {
            if (input[cursor].to > a) active.push_back(&input[cursor]);
            ++cursor;
        }
        if (active.size() > 64 || !net.data.spend(active.size())) return net.fail(road.way.id,"has too many overlapping kerbs");
        Width chosen{a,b,road.half,road.half,origin,origin->year,false};
        if (!active.empty()) {
            const auto& best = **std::min_element(active.begin(),active.end(),[](const auto* x, const auto* y){ return preferred(*x,*y); });
            chosen = {a,b,mm(best.at(a)),mm(best.at(b)),best.source,best.year,best.measured};
            for (const auto* other : active) {
                if (!other->measured || best.source == other->source) continue;
                const double difference = mm(std::max(std::abs(other->at(a)-chosen.a),std::abs(other->at(b)-chosen.b)));
                if (difference <= tol) continue;
                const auto names = std::make_pair(Text(best.source->name),Text(other->source->name));
                const auto found = last.find(names);
                if (found != last.end()) {
                    auto& row = road.conflicts[found->second];
                    if (get(row,"to").as_double() == a && get(row,"year").as_int() == best.year &&
                        get(row,"otherYear").as_int() == other->year) {
                        row.set("to",b);
                        row.set("length",mm(b-get(row,"from").as_double()));
                        row.set("distance",std::max(difference,get(row,"distance").as_double()));
                        continue;
                    }
                }
                if (road.conflicts.size() >= 65536 || !net.data.spend(256)) return net.fail(road.way.id,"has too many disagreements");
                last[names] = road.conflicts.size();
                road.conflicts.emplace_back(Object{{"side",side},{"from",a},{"to",b},{"length",mm(b-a)},{"distance",difference},
                    {"source",best.source->name},{"year",best.year},{"other",other->source->name},{"otherYear",other->year}});
            }
        }
        const double lo = std::min(chosen.a,chosen.b), hi = std::max(chosen.a,chosen.b);
        if (!output.empty()) {
            auto& prev = output.back();
            if (prev.source == chosen.source && prev.measured == chosen.measured && prev.year == chosen.year &&
                std::max(high,hi)-std::min(low,lo) <= 2*tol) {
                low = std::min(low,lo);
                high = std::max(high,hi);
                prev.a = prev.b = mm((high+low)*0.5);
                prev.to = b;
                continue;
            }
        }
        low = lo;
        high = hi;
        if (hi-lo <= 2*tol) chosen.a = chosen.b = mm((lo+hi)*0.5);
        output.push_back(chosen);
    }
    input = std::move(output);
    return true;
}
}  // namespace

Road* target(Network& net, const Feature& row) {
    const auto id = label(row.attr("way"));
    if (auto it = net.roads.find(id); it != net.roads.end()) return &it->second;
    if (auto it = net.roads.find(row.source->name+"/"+id); it != net.roads.end()) return &it->second;
    if (!net.data.spend(net.roads.size())) return nullptr;
    Road* result = nullptr;
    double best = 10000;
    for (auto& [name,road] : net.roads) {
        if (!id.empty()) {
            if (road.feature->id() != id) continue;
            if (result) return nullptr;
            result = &road;
        } else if (!row.path.empty()) {
            if (!net.data.spend(road.way.points.size())) return nullptr;
            const auto n = road.line.nearest(row.path[row.path.size()/2]);
            if (n.distance < best) { result = &road; best = n.distance; }
        }
    }
    return result;
}

bool widths(Network& net) {
    for (const auto& row : net.data.features) if (one(row.role(),{"kerb","width"})) {
        auto* road = target(net,row);
        if (!road) return net.fail(key(row),"needs an unambiguous way");
        if (!add_kerb(net,row,*road)) return false;
    }
    for (auto& [name,road] : net.roads) {
        if (!resolve(net,road,road.sides[0],"left") || !resolve(net,road,road.sides[1],"right")) return false;
    }
    return true;
}
}  // namespace jage::roads::survey
