#include "road_window.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

#include "jage/jobs/jobs.hpp"

namespace jage::editor::road_window {
namespace {
struct Choice { const char* key; const char* label; };
constexpr Choice tools[] = {
    {"move","Move"},{"draw","Draw"},{"join","Join"},
    {"split","Split"},{"lift","Lift"},{"widen","Widen"},
    {"roundabout","Roundabout"},{"thing","Thing"},{"row","Pillar Row"}
};
constexpr Choice snaps[] = {
    {"roads","Roads"},{"direction","Direction"},{"contour","Contour"},
    {"climb","Steepest Climb"},{"free","Free"}
};
bool known(std::span<const Choice> list, const std::string& key) {
    return std::any_of(list.begin(),list.end(),[&](const Choice& c){ return c.key == key; });
}

CommandResult tool(Session& s, const CommandArgs& args) {
    auto& st = state(s);
    if (!st.drawing) return CommandResult::fail("Open a road network");
    const auto name = args.str("tool",st.tool), kind = args.str("kind",st.kind), snap = args.str("snap",st.snap);
    if (!known(tools,name) || !known(snaps,snap) || !roads::find_kind(kind,st.drawing->kinds))
        return CommandResult::fail("Choose a road tool, kind and snap mode");
    if (args.get("tool") || args.get("kind")) cancel(st);
    st.kind = kind;
    st.tool = name;
    if (name == "row" && !st.selected.way.empty()) st.along = st.selected.way;
    st.top = true;
    st.snap = snap;
    st.cut = args.flag("cut",st.cut);
    s.touch("roads");
    return CommandResult::success(Object{{"tool",name},{"kind",kind},{"snap",snap},{"cut",st.cut}});
}
constexpr CommandParam params[] = {{"tool","string","move, draw, join, split, lift, widen, roundabout, thing or row"},
    {"kind","string","Way kind"},{"snap","string","roads, direction, contour, climb or free"},{"cut","bool","Show cut and fill"}};
JAGE_EDITOR_COMMAND("roads.tool","Road Tools","Tools","","Choose a road tool and snapping",params,&tool,true,false,false,None);

struct Hit {
    XZ at;
    std::string way;
    double m = 0;
    Value end;
};
Hit nearest(const State& st, XZ at, std::string_view except, double reach) {
    Hit result;
    result.at = at;
    for (const auto& [id,line] : st.drawing->lines) {
        if (id == except) continue;
        if (st.tool == "draw") {
            const auto* w = st.drawing->way(id);
            const auto rail = [&](const std::string& kind) {
                const auto* k = roads::find_kind(kind,st.drawing->kinds);
                return k && std::any_of(k->strips.begin(),k->strips.end(),[](const auto& strip) { return strip.use == "rail"; });
            };
            if (w && rail(st.kind) != rail(w->kind)) continue;
        }
        const auto n = line.nearest(at);
        if (n.distance >= reach) continue;
        reach = n.distance;
        result.at = line.at(n.metre).position;
        result.way = id;
        result.m = n.metre;
        result.end = Object{{"on",id},{"at",roads::write_place(line.place(n.metre))},{"join","mouth"}};
    }
    return result;
}
XZ slope(const roads::Ground& ground, XZ a) {
    return {ground({a.x+1,a.z})-ground({a.x-1,a.z}),ground({a.x,a.z+1})-ground({a.x,a.z-1})};
}
void sample_slope(State& st) {
    if (!st.draft || st.draft->pending || st.draft->gradient || !st.drawing->worker_ground ||
        (st.snap != "contour" && st.snap != "climb") || !jobs::started()) return;
    auto work = std::make_shared<Slope>();
    st.draft->pending = work;
    jobs::JobDesc job;
    job.name = "road-snap";
    job.subsystem = "editor";
    job.background = job.top_level = true;
    job.fn = [work,source = st.drawing,at = st.draft->at] {
        work->direction = slope(source->worker_ground(),at);
        work->ready.store(true,std::memory_order_release);
    };
    jobs::run(std::move(job));
}
Hit snap(const State& st, XZ at) {
    if (st.snap == "roads") return nearest(st,at,st.draft ? st.draft->way : "",12/st.map.zoom);
    Hit hit;
    hit.at = at;
    if (!st.draft || st.snap == "free") return hit;
    const auto a = st.draft->at;
    const double x = at.x-a.x, z = at.z-a.z;
    double angle = std::atan2(z,x);
    if (st.snap == "direction") {
        constexpr double step = std::numbers::pi/12;
        angle = step*std::round(angle/step);
    } else {
        const auto [gx,gz] = st.draft->gradient ? *st.draft->gradient : slope(st.drawing->ground,a);
        if (gx == 0 && gz == 0) return hit;
        angle = std::atan2(gz,gx);
        if (st.snap == "contour") angle += std::numbers::pi/2;
    }
    const double u = std::cos(angle), v = std::sin(angle), along = x*u+z*v;
    hit.at = {a.x+u*along,a.z+v*along};
    return hit;
}
Value batch(Array steps) { return Object{{"op","batch"},{"steps",std::move(steps)}}; }
Value set(const std::string& id, Object fields) { return Object{{"op","set"},{"on",id},{"set",std::move(fields)}}; }
void draw(Session& s, XZ at) {
    auto& st = state(s);
    sample_slope(st);
    if (st.draft && st.draft->pending && (st.snap == "contour" || st.snap == "climb")) {
        st.draft->click = at;
        return;
    }
    const auto hit = snap(st,at);
    st.cursor = hit.at;
    if (!st.draft) {
        st.draft = Draft{hit.at,hit.end,{},{},{},{}};
        sample_slope(st);
        return;
    }
    const auto a = *st.draft;
    if (std::hypot(a.at.x-hit.at.x,a.at.z-hit.at.z) < 0.01) return;
    const auto point = [](XZ p){ return Object{{"id",roads::hand_id('p')},{"at",pair(p)}}; };
    const auto id = a.way.empty() ? roads::hand_id('w') : a.way;
    Value op;
    if (a.way.empty()) {
        const Value way = Object{{"id",id},{"kind",st.kind},{"from",a.end},{"to",hit.end},
                                 {"points",Array{point(a.at),point(hit.at)}}};
        op = Object{{"op","add"},{"list","ways"},{"value",way}};
    } else {
        op = Object{{"op","add"},{"list","points"},{"on",id},{"value",point(hit.at)}};
        if (!hit.end.is_null()) op = batch({op,set(id,{{"to",hit.end}})});
    }
    if (hit.end.is_null()) st.draft = Draft{hit.at,{},id,{},{},{}};
    else st.draft.reset();
    st.selected = {id,id,hit.at};
    edit(s,std::move(op));
}

void split(Session& s, XZ at, bool ring) {
    auto& st = state(s);
    const auto hit = nearest(st,at,"",12/st.map.zoom);
    const auto* w = st.drawing->way(hit.way);
    if (!w) return;
    const auto& line = st.drawing->lines.find(hit.way)->second;
    const auto place = line.place(hit.m);
    auto point = place.point;
    Array steps;
    if (std::abs(place.offset)*st.map.zoom > 8) {
        point = roads::hand_id('p');
        Value insert = Object{{"op","add"},{"list","points"},{"on",w->id},
                              {"value",Object{{"id",point},{"at",pair(hit.at)}}}};
        for (const auto& p : w->points) {
            if (line.metres({p.id,0}).value_or(0) > hit.m) { insert.set("before",p.id); break; }
        }
        steps.push_back(std::move(insert));
    }
    const auto tail = roads::hand_id('w');
    steps.emplace_back(Object{{"op","split"},{"on",w->id},{"at",point},{"id",tail}});
    st.selected = {tail+"."+point,tail,hit.at};
    if (ring) {
        const auto node = roads::hand_id('n');
        const auto centre = std::abs(place.offset)*st.map.zoom <= 8 ? line.at(hit.m-place.offset).position : hit.at;
        steps.emplace_back(Object{{"op","add"},{"list","nodes"},{"value",Object{
            {"id",node},{"at",pair(centre)},{"as","roundabout"},{"set",Object{{"across",20}}}}}});
        steps.push_back(set(w->id,{{"to",node}}));
        steps.push_back(set(tail,{{"from",node}}));
        st.selected = {node,tail,centre,true};
    }
    edit(s,batch(std::move(steps)));
}
}  // namespace

void poll_snap(Session& s, Element& map) {
    auto& st = state(s);
    if (!st.draft) return;
    sample_slope(st);
    auto& draft = *st.draft;
    if (!draft.pending || !draft.pending->ready.load(std::memory_order_acquire)) return;
    draft.gradient = draft.pending->direction;
    draft.pending.reset();
    st.cursor = snap(st,st.cursor).at;
    map.mark_paint_dirty();
    if (const auto click = std::exchange(draft.click,{})) draw(s,*click);
}

std::string kind_title(std::string_view kind) {
    constexpr Choice titles[] = {
        {"mountain-road","Mountain Road"},{"town-street","Town Street"},
        {"village-street","Village Street"},{"lane","Lane"},
        {"farm-track","Farm Track"},{"footpath","Footpath"},{"stair","Stair"},
        {"stream","Stream"},{"railway","Railway"},{"wall","Wall"},
        {"fence","Fence"},{"railing","Railing"},{"guard-rail","Guard Rail"},{"hedge","Hedge"}
    };
    for (const auto& title : titles) if (kind == title.key) return title.label;
    std::string name(kind);
    std::replace(name.begin(),name.end(),'-',' ');
    for (std::size_t i = 0; i < name.size(); ++i)
        if ((i == 0 || name[i-1] == ' ') && name[i] >= 'a' && name[i] <= 'z') name[i] = static_cast<char>(name[i]-'a'+'A');
    return name;
}

void kinds(Session& s, Element& parent) {
    const auto& st = state(s);
    add_child(parent,"Label","","jage-row--primary","Kinds");
    auto& row = bar(parent);
    const auto add = [&](const roads::Kind& kind) {
        const auto name = kind_title(kind.name);
        button(row,"road-kind-"+kind.name,name,st.kind == kind.name).on_click = [&s,id = kind.name](Element&){
            (void)s.run("roads.tool",Object{{"tool","draw"},{"kind",id}});
        };
    };
    for (const auto& kind : roads::ready_kinds()) add(kind);
    for (const auto& kind : st.drawing->kinds) if (!roads::find_kind(kind.name)) add(kind);
}

void tool_bar(Session& s, Element& parent) {
    const auto& st = state(s);
    for (const auto& choice : tools)
        button(parent,std::string("road-tool-")+choice.key,choice.label,st.tool == choice.key).on_click =
            [&s,key = choice.key](Element&){ (void)s.run("roads.tool",Object{{"tool",key}}); };
    for (std::size_t i = 0; i < std::size(snaps); ++i) if (st.snap == snaps[i].key)
        button(parent,"road-snap",std::string("Snap  ")+snaps[i].label).on_click =
            [&s,i](Element&){ (void)s.run("roads.tool",Object{{"snap",snaps[(i+1)%std::size(snaps)].key}}); };
    button(parent,"road-cut","Cut and Fill",st.cut).on_click =
        [&s](Element&){ (void)s.run("roads.tool",Object{{"cut",!state(s).cut}}); };
}

bool tool_down(Session& s, XZ at, int mouse) {
    auto& st = state(s);
    if (mouse == 1) { cancel(st); return true; }
    if (mouse != 0) return false;
    if (st.tool == "thing" || st.tool == "row") { place_thing(s,at); return true; }
    if (st.tool == "draw") { draw(s,at); return true; }
    if (st.tool == "roundabout") {
        for (const auto& h : st.drawing->handles) if (h.node && std::hypot(at.x-h.at.x,at.z-h.at.z)*st.map.zoom < 12) {
            st.selected = h;
            edit(s,set(h.id,{{"as","roundabout"}}));
            return true;
        }
    }
    if (st.tool == "split" || st.tool == "roundabout") {
        split(s,at,st.tool == "roundabout");
        return true;
    }
    return false;
}

void gesture(Session& s, XZ at, bool commit) {
    auto& st = state(s);
    auto& drag = st.drag;
    if (st.draft) st.cursor = snap(st,at).at;
    if (!drag.active || drag.pan) return;
    const auto h = drag.handle;
    const double dx = at.x-drag.start.x, dz = at.z-drag.start.z;
    drag.now = {h.at.x+dx,h.at.z+dz};
    const auto* way = st.drawing->way(h.way);
    const auto it = st.drawing->lines.find(h.way);
    Value op;
    if (st.tool == "move") {
        if (const auto* t = st.drawing->foot(h.id)) op = move_foot(*st.drawing,*t,drag.now);
        else op = Object{{"op",h.node ? "move-junction" : "move"},{"on",h.id},{"at",pair(drag.now)}};
    } else if (way && it != st.drawing->lines.end()) {
        const auto& line = it->second;
        const auto sample = line.at(line.nearest(h.at).metre);
        if (st.tool == "join" && !h.node && !way->points.empty()) {
            const bool start = h.id == way->id+"."+way->points.front().id;
            const auto hit = nearest(st,at,way->id,16/st.map.zoom);
            if (!hit.way.empty() && (start || h.id == way->id+"."+way->points.back().id)) {
                drag.now = hit.at;
                op = batch({set(h.id,{{"at",pair(hit.at)}}),set(way->id,{{start ? "from" : "to",hit.end}})});
            }
        } else if (st.tool == "lift") {
            drag.now.x = h.at.x;
            drag.change = sample.height-dz;
            op = set(h.id,{{"y",drag.change},{"lift",nullptr}});
        } else if (st.tool == "widen" && !h.node) {
            const double distance = (at.x-h.at.x)*sample.direction.z-(at.z-h.at.z)*sample.direction.x;
            drag.left = distance > 0;
            drag.change = std::clamp(std::abs(distance),0.1,1000.);
            op = set(h.id,{{drag.left ? "l" : "r",drag.change}});
        }
    }
    if (!commit) {
        drag.operation = std::move(op);
        ++st.serial;
        return;
    }
    st.pending.reset();
    st.selected = h;
    if (std::hypot(dx,dz)*st.map.zoom > 2 && !op.is_null()) {
        const auto object = st.drawing->objects.find(h.id);
        if (object == st.drawing->objects.end()) edit(s,std::move(op));
        else {
            const auto& obj = object->second;
            if (!current_object(s,*st.drawing,obj)) { cancel(st); return; }
            (void)s.run("roads.object",Object{{"id",obj.entity},{"at",pair({obj.pivot.x+dx,obj.pivot.z+dz})}});
        }
    } else {
        st.finished.reset();
        select(s,h,false);
    }
}
}  // namespace jage::editor::road_window
