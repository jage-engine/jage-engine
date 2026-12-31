#include "road_window.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::editor::road_window {
ui::Color token(const Element& e, std::string_view name) {
    auto c = e.style().color;
    (void)e.custom_style().try_get(name,c);
    return c;
}
Element& button(Element& parent, std::string_view id, std::string_view title, bool on) {
    return add_child(parent,"Button",id,on ? "jage-row jage-row--selected" : "jage-row",title);
}
Element& bar(Element& parent) { return add_child(parent,"VisualElement","","jage-toolbar jage-road-bar"); }
void input(Element& parent, std::string_view id, std::string& text) {
    auto& box = add_child(parent,"TextField",id,"jage-grow");
    box.set_text(text);
    box.on_text_changed = [&text](Element& el){ text = el.text(); };
}
static std::string distance_text(double m) {
    const auto rounded = std::round(m*10);
    return core::json::shortest_number(rounded == 0 ? 0 : rounded/10)+" m";
}

static std::string way_title(const State& st, const roads::Way& way, bool brief) {
    const auto& d = *st.drawing;
    if (!way.name.empty()) return way.name;
    const auto order = std::to_string(&way-d.network.ways.data()+1);
    auto name = kind_title(way.kind);
    if (brief) return name+" "+order;
    const auto line = d.lines.find(way.id);
    if (line != d.lines.end()) name += ", "+distance_text(line->second.length());
    return name+", "+order+" of "+std::to_string(d.network.ways.size());
}

std::string way_title(const State& st, std::string_view id, bool brief) {
    const auto* way = st.drawing->way(id);
    return way ? way_title(st,*way,brief) : "Road";
}

std::string node_title(const State& st, std::string_view id) {
    const auto& nodes = st.drawing->network.nodes;
    for (std::size_t i = 0; i < nodes.size(); ++i) if (str(nodes[i],"id") == id) {
        const auto type = str(nodes[i],"as") == "roundabout" ? "Roundabout" : "Junction";
        return std::string(type)+" "+std::to_string(i+1);
    }
    return "Junction";
}

std::string point_title(const State& st, const roads::Way& way, std::string_view place) {
    const auto parsed = roads::parse_place(place);
    const auto it = st.drawing->lines.find(way.id);
    std::string label = "Point";
    if (parsed) {
        for (std::size_t i = 0; i < way.points.size(); ++i) if (way.points[i].id == parsed->point) {
            label += " "+std::to_string(i+1);
            break;
        }
        if (it != st.drawing->lines.end())
            if (const auto m = it->second.metres(*parsed)) label += " ("+distance_text(*m)+")";
    }
    return label;
}

std::string corner_title(const State& st, std::string_view key) {
    const auto split = key.find('|');
    if (split == std::string_view::npos) return "Corner";
    return way_title(st,key.substr(0,split),true)+" / "+way_title(st,key.substr(split+1),true);
}

static std::string object_title(const State& st, std::string_view id) {
    const auto it = st.drawing->objects.find(id);
    if (it != st.drawing->objects.end() && !it->second.name.empty()) return it->second.name;
    if (id.contains('/')) return pillar_title(id);
    if (const auto* t = st.drawing->foot(id)) {
        if (t->building) return "the building corner";
        if (t->radius > 0) return "the pillar";
    }
    return "the obstacle";
}

static std::string width_text(double value, int places = 2) {
    char buf[64];
    const auto end = std::to_chars(buf,buf+sizeof buf,value,std::chars_format::fixed,places);
    if (end.ec != std::errc{}) return distance_text(value);
    return std::string(buf,end.ptr)+" m";
}

std::string finding_text(const State& st, const roads::Problem& finding) {
    const auto& m = finding.measure;
    if (m.way.empty()) return finding.sentence;
    const auto place = std::string("At ")+distance_text(m.metre)+" on "+way_title(st,m.way,true);
    const auto& kind = finding.field;
    const auto subject = kind == "kerb" || kind == "refuge" ? std::string{} : object_title(st,finding.item);
    const auto at = place+", ";
    if (kind == "beside")
        return at+subject+" needs "+width_text(m.required)+" of clearance beside the lane.";
    if (kind == "step-back")
        return at+subject+" blocks the lane, so the road must shift sideways.";
    if (kind == "round")
        return at+subject+" extends into the lane and needs a rounded kerb.";
    if (kind == "island")
        return at+subject+" is in the lane and needs a traffic island.";
    if (kind == "split")
        return at+subject+" blocks the lane, so traffic needs a way past on both sides.";
    if (kind == "narrow")
        return at+subject+" extends into the lane, so the road must narrow here.";
    if (kind == "stand")
        return at+subject+" is in the lane and needs room for traffic to pass.";
    const int places = std::round(m.actual*100) == std::round(m.required*100) ? 3 : 2;
    const auto have = width_text(m.actual,places), need = width_text(m.required,places);
    if (kind == "passage")
        return at+subject+" leaves "+have+" of pavement where pedestrians need "+need+".";
    if (kind == "needs.lane")
        return at+subject+" leaves "+have+" of lane where traffic needs "+need+".";
    if (kind == "needs.clear")
        return at+subject+" is "+have+" from the road and needs "+need+" of clearance.";
    if (kind == "needs.answer")
        return at+"the road is "+have+" wide but the island needs "+need+".";
    if (kind == "kerb")
        return at+"the kerb is "+have+" high and must be no higher than "+need+".";
    if (kind == "refuge")
        return at+"the crossing leaves "+have+" to wait where pedestrians need "+need+".";
    return finding.sentence;
}

void take(Session& s, Element& parent, std::string_view target) {
    auto& st = road_window::state(s);
    const std::string id(target.empty() ? std::string_view(st.selected.id) : target);
    for (const auto& change : st.drawing->hand.edits) if (str(change,"on") == id) {
        const auto& fields = field(change,"set").as_object();
        for (const auto& entry : fields) {
            const auto& key = entry.first;
            if (key == "corrected") continue;
            auto& reset = button(parent,"road-take-"+key,"◇  Go back to the survey");
            reset.set_attribute("tooltip",id+" / "+key);
            reset.on_click = [&s,key,id,node = st.selected.node && target.empty()](Element&){
                edit(s,Object{{"op",node && key == "at" ? "take-junction" : "take"},{"on",id},{"field",key}});
            };
        }
    }
}

namespace {
void draw_line(ui::DrawList& out, XZ a, XZ b, float width, ui::Color color) {
    out.line(static_cast<float>(a.x),static_cast<float>(a.z),static_cast<float>(b.x),static_cast<float>(b.z),width,color);
}
void point(ui::DrawList& out, XZ p, float r, ui::Color color) {
    const float radii[]{r,r,r,r};
    out.rect({static_cast<float>(p.x)-r,static_cast<float>(p.z)-r,2*r,2*r},color,radii);
}
void grid(const Map& map, const Element& e, ui::DrawList& out, const Rect& r) {
    const auto origin = map.ground(r,static_cast<double>(r.x),static_cast<double>(r.y));
    const auto line = token(e,"--line"), axis = token(e,"--line-strong"), dim = token(e,"--fg-dim");
    double step = 0.2;
    for (double size : {0.2,0.5,1.,2.,5.,10.,20.,50.,100.,200.,500.,1000.,2000.}) {
        step = size;
        if (step*map.zoom >= 80) break;
    }
    for (bool vertical : {true,false}) {
        const double start = vertical ? origin.x : origin.z;
        const double first = std::ceil(start/step);
        const float span = vertical ? r.width : r.height;
        const int count = static_cast<int>(static_cast<double>(span)/(step*map.zoom))+1;
        for (int i = 0; i < count; ++i) {
            const double m = (first+i)*step;
            const float at = static_cast<float>((m-start)*map.zoom);
            if (at > span) break;
            const auto ink = m == 0 ? axis : line;
            if (vertical) out.line(r.x+at,r.y,r.x+at,r.y+r.height,1,ink);
            else out.line(r.x,r.y+at,r.x+r.width,r.y+at,1,ink);
            if (at < (vertical ? 64 : 20) || at > span-(vertical ? 64 : 20)) continue;
            if (const auto* fonts = out.paint_fonts()) {
                ui::TextStyle style;
                style.font_size = e.style().font_size;
                const auto label = ui::layout_text(distance_text(m),style,*fonts);
                out.text(label,*fonts,r.x+3+(vertical ? at : 0),r.y+2+(vertical ? 0 : at),dim,style.font_size);
            }
        }
    }
}

void light_corner(const State& st, const Rect& r, ui::DrawList& out, ui::Color color) {
    const auto& d = *st.drawing;
    const auto screen = [&](XZ p){ return st.map.screen(r,p); };
    for (const auto& area : d.network.areas) {
        if (str(area,"id") != st.corner_area) continue;
        const auto& corners = field(area,"surveyCorners").as_array();
        for (const auto& c : corners) {
            const auto& points = field(c,"line").as_array();
            if (str(c,"pair") != st.corner_pair || points.size() < 2) continue;
            for (std::size_t i = 1; i < points.size(); ++i)
                draw_line(out,screen(position(points[i-1])),screen(position(points[i])),4,color);
            return;
        }
        const auto& ends = field(area,"holds").as_array();
        for (std::size_t i = 0; i < ends.size(); ++i) {
            const auto& a = ends[i].as_string();
            const auto& b = ends[(i+1)%ends.size()].as_string();
            const auto left = a.substr(0,a.find('.')), right = b.substr(0,b.find('.'));
            if (left+"|"+right != st.corner_pair || !d.lines.contains(left) || !d.lines.contains(right)) continue;
            const auto edge = [&](const roads::Line& line, bool start, bool first, double offset) {
                const double m = std::min(offset,line.length()*0.5);
                const auto v = line.at(start ? m : line.length()-m);
                const double width = first == start ? v.left : -v.right;
                return screen({v.position.x+width*v.direction.z,v.position.z-width*v.direction.x});
            };
            const auto from = [&](double m){ return edge(d.lines.at(left),a.ends_with(".from"),true,m); };
            const auto to = [&](double m){ return edge(d.lines.at(right),b.ends_with(".from"),false,m); };
            draw_line(out,from(8),from(0),4,color);
            draw_line(out,from(0),to(0),4,color);
            draw_line(out,to(0),to(8),4,color);
            return;
        }
    }
}

void paint(Session& s, Element& e, ui::DrawList& out, const Rect& r) {
    JAGE_PROFILE_ZONE("editor.roads.paint","editor");
    const auto& st = road_window::state(s);
    if (!st.drawing) return;
    const auto& d = *st.drawing;
    const auto screen = [&](XZ p){ return st.map.screen(r,p); };
    const auto fg = token(e,"--fg-strong"), accent = token(e,"--accent"), old = token(e,"--warning");
    out.push_clip(r);
    out.rect(r,token(e,"--bg-0"));
    if (st.show && st.photograph) {
        const auto& photo = *st.photograph;
        const auto a = screen(photo.first), b = screen(photo.last);
        out.image({static_cast<float>(a.x),static_cast<float>(a.z),static_cast<float>(b.x-a.x),static_cast<float>(b.z-a.z)},
                  {core::fnv1a64("roadplan:ground") | 1u,photo.image.width,photo.image.height},{1,1,1,static_cast<float>(st.strength)});
    } else grid(st.map,e,out,r);
    for (const auto& trace : d.survey) {
        double phase = 0;
        for (std::size_t i = 1; i < trace.points.size(); ++i) {
            const auto a = screen(trace.points[i-1]), b = screen(trace.points[i]);
            const double length = std::hypot(b.x-a.x,b.z-a.z);
            if (!trace.broken) draw_line(out,a,b,1,old);
            else if (length > 0) {
                const auto along = [&](double t){ return XZ{a.x+(b.x-a.x)*t/length,a.z+(b.z-a.z)*t/length}; };
                for (double t = -phase; t < length && t < 16384; t += 10)
                    if (t+6 > 0) draw_line(out,along(std::max(t,0.)),along(std::min(t+6,length)),1,old);
                phase = std::fmod(phase+length,10.);
            }
        }
    }
    paint_paths(st,e,out,r);
    paint_things(st,e,out,r);
    outline(st,e,out,r);
    if (!st.corner_pair.empty()) light_corner(st,r,out,token(e,"--ok"));
    const auto border = token(e,"--bg-0");
    for (const auto& h : d.handles) {
        const auto p = screen(h.at);
        if (!r.contains(static_cast<float>(p.x),static_cast<float>(p.z))) continue;
        point(out,p,h.node ? 7.f : 5.f,border);
        point(out,p,h.node ? 5.f : 3.f,st.selected.id == h.id ? accent : fg);
    }
    if (st.drag.active && !st.drag.pan && !d.foot(st.drag.handle.id)) {
        const auto p = screen(st.drag.now);
        draw_line(out,screen(st.drag.handle.at),p,2,accent);
        point(out,p,6,accent);
    }
    out.pop_clip();
}

void pointer(Session& s, Element& e, const ui::PointerEventRef& ev) {
    auto& st = road_window::state(s);
    if (!st.drawing) return;
    e.mark_paint_dirty();
    if ((ev.kind == "up" || ev.kind == "cancel") && e.document()) e.document()->release_pointer(e,ev.pointer_id);
    const auto r = e.box().world;
    const auto at = st.map.ground(r,static_cast<double>(ev.x),static_cast<double>(ev.y));
    auto& drag = st.drag;
    if (ev.kind == "move" && st.draft) gesture(s,at,false);
    if (ev.kind == "wheel") {
        st.map.zoom = std::clamp(st.map.zoom*std::pow(1.15,-static_cast<double>(ev.wheel_y)),0.05,400.);
        const auto after = st.map.ground(r,static_cast<double>(ev.x),static_cast<double>(ev.y));
        st.map.centre.x += at.x-after.x;
        st.map.centre.z += at.z-after.z;
    } else if (ev.kind == "down") {
        if (tool_down(s,at,ev.button)) return;
        drag = {};
        drag.active = true;
        drag.start = drag.now = at;
        double best = 11/st.map.zoom;
        if (ev.button == 0) for (const auto& h : st.drawing->handles) {
            double distance = std::hypot(h.at.x-at.x,h.at.z-at.z);
            if (st.tool == "widen" && !h.node) {
                const auto it = st.drawing->lines.find(h.way);
                if (it == st.drawing->lines.end()) continue;
                const auto v = it->second.at(it->second.nearest(h.at).metre);
                for (double width : {v.left,-v.right})
                    distance = std::min(distance,std::hypot(h.at.x+v.direction.z*width-at.x,h.at.z-v.direction.x*width-at.z));
            }
            if (distance < best) { best = distance; drag.handle = h; }
        }
        if (ev.button == 0 && st.tool == "move") for (const auto& t : st.drawing->review.feet) {
            const double distance = std::hypot(t.at.x-at.x,t.at.z-at.z);
            if (distance <= best) { best = distance; drag.handle = {t.id,{},t.at}; }
        }
        drag.pan = drag.handle.id.empty();
        if (e.document()) (void)e.document()->capture_pointer(e,ev.pointer_id);
    } else if (ev.kind == "cancel") cancel(st);
    else if (drag.active && (ev.kind == "move" || ev.kind == "up")) {
        if (drag.pan) {
            st.map.centre.x += drag.start.x-at.x;
            st.map.centre.z += drag.start.z-at.z;
        } else {
            gesture(s,at,ev.kind == "up");
        }
        if (ev.kind == "up") drag = {};
    }
}

void photo_controls(Session& s, Element& root) {
    auto& st = road_window::state(s);
    add_child(root,"Label","","jage-row--primary","Photograph");
    input(root,"road-picture",st.picture);
    add_child(root,"Label","","jage-dim","Corners in metres  NW x,z, SE x,z");
    input(root,"road-corners",st.corners);
    auto& row = bar(root);
    button(row,"road-load","Place").on_click = [&s](Element&){
        auto& current = road_window::state(s);
        Value corners;
        core::json::ParseError error;
        if (!core::json::parse("["+current.corners+"]",corners,error)) {
            current.message = "Enter four numbers";
            s.touch("roads");
            return;
        }
        (void)s.run("roads.photograph",Object{{"file",current.picture},{"corners",corners}});
    };
    if (!st.photograph) return;
    button(row,"road-show","Show",st.show).on_click = [&s](Element&){
        (void)s.run("roads.photograph",Object{{"show",!road_window::state(s).show}});
    };
    add_child(row,"Label","","jage-dim","Strength");
    auto& slider = add_child(row,"Slider","road-strength","jage-grow");
    slider.set_attribute("min","0");
    slider.set_attribute("max","1");
    slider.set_value(st.strength);
    slider.on_change = [&s](Element& el){ (void)s.run("roads.photograph",Object{{"strength",el.value()}}); };
}

std::string evidence(const Value& v) {
    const auto year = field(v,"year").as_int();
    auto label = str(v,"source");
    if (year) label += " " + std::to_string(year);
    if (v.find("other")) return label+" / "+str(v,"other")+" "+std::to_string(field(v,"otherYear").as_int());
    if (v.find("state")) label += str(v,"state") == "measured" ? ", measured" : ", filled";
    return label;
}
std::string survey_finding(const State& st, const Value& row) {
    const auto& type = str(row,"type");
    const auto& on = str(row,"on");
    if (type == "corners") {
        const auto place = st.drawing->place(row);
        const auto title = node_title(st,place.id)+(place.way.empty() ? "" : " on "+way_title(st,place.way,true));
        return "Check the estimated corners at "+title+" against the photograph.";
    }
    if (type == "corner") {
        const auto where = corner_title(st,str(row,"pair"));
        return "Two survey lines disagree at "+where+", so check which follows the kerb in the photograph.";
    }
    const auto& d = *st.drawing;
    const auto origin = d.stations.find(on);
    const double m = row.find("point") ? field(row,"point").as_double()-(origin != d.stations.end() ? origin->second : 0) :
        (field(row,"from").as_double()+field(row,"to").as_double())*0.5;
    const auto place = std::string("At ")+distance_text(m)+" on "+way_title(st,on,true);
    const auto gap = width_text(field(row,"distance").as_double());
    if (type == "disagreement")
        return place+", the surveyed kerbs differ by "+gap+", so check the edge against the photograph.";
    const auto reference = str(row,"against")+" ("+str(row,"when")+")";
    return place+", check the line because it differs from "+reference+" by "+gap+".";
}

Element& finding_row(Element& root, const std::string& id, const std::string& text, bool selected = false) {
    auto& row = button(root,id,"",selected);
    row.add_class("jage-road-check");
    add_child(row,"Label",id.empty() ? "" : id+"-label","jage-road-finding",text).set_picking(false);
    return row;
}

void review(Session& s, Element& root) {
    auto& st = road_window::state(s);
    const auto& d = *st.drawing;
    auto& tools = bar(root);
    add_child(tools,"Label","","jage-grow jage-row--primary",std::string("Checks")+"  "+std::to_string(d.checks.size()));
    button(tools,"road-next","Next").on_click = [&s](Element&){ (void)s.run("roads.next"); };
    tools.find("road-next")->set_enabled(!d.checks.empty());
    button(tools,"road-done","Done").on_click = [&s](Element&){ (void)s.run("roads.done"); };
    tools.find("road-done")->set_enabled(st.current && *st.current < d.checks.size() && !d.checks[*st.current].find("foot"));
    for (std::size_t i = 0; i < d.checks.size(); ++i) {
        const auto& row = d.checks[i];
        const auto detail = d.street_checks.find(i);
        const auto label = detail == d.street_checks.end() ? survey_finding(st,row) : finding_text(st,detail->second);
        auto& check = finding_row(root,"road-check-"+std::to_string(i),label,st.current == i);
        std::string note = str(row,"on");
        if (str(row,"type") == "corner") note += "  "+str(row,"kept")+" / "+str(row,"line");
        if (str(row,"type") == "disagreement") note += "  "+evidence(row);
        if (detail != d.street_checks.end()) note += "  "+detail->second.measure.way;
        check.set_attribute("tooltip",note);
        check.on_click =
            [&s,i](Element&){ (void)s.run("roads.next",Object{{"index",static_cast<std::uint64_t>(i)}}); };
    }
    for (const auto& p : d.problems) {
        auto& issue = finding_row(root,"",finding_text(st,p));
        issue.set_attribute("tooltip",p.item+"  "+p.measure.way);
        issue.on_click = [&s,id = p.item,m = p.measure](Element&){
            const auto& drawing = *road_window::state(s).drawing;
            if (m.way.empty()) select(s,drawing.place(Object{{"on",id}}),true);
            else select(s,drawing.place(Object{{"on",m.way},{"from",m.metre},{"to",m.metre}}),true);
        };
    }
}

class RoadsPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "roads"; }
    void build(Session& s, Element& root) override {
        auto& st = road_window::state(s);
        auto& files = bar(root);
        input(files,"road-file",st.file);
        button(files,"road-open","Open").on_click = [&s](Element&){
            (void)s.run("roads.open",Object{{"file",road_window::state(s).file}});
        };
        button(files,"road-new","New").on_click = [&s](Element&){
            (void)s.run("roads.edit",Object{{"file",road_window::state(s).file},{"create",true}});
        };
        auto& controls = bar(root);
        auto& top = button(controls,"road-top","Top View",st.top);
        top.on_click = [&s](Element&){ (void)s.run("roads.top"); };
        top.set_enabled(st.drawing != nullptr);
        if (st.drawing) button(controls,"road-profile","Height Profile").on_click = [&s](Element&){
            (void)s.run("window.show",Object{{"panel","road_profile"}});
        };
        if (!st.message.empty()) add_child(root,"Label","","jage-hint",st.message);
        if (!st.drawing) return;
        auto& list = add_child(root,"ScrollView","roads-list","jage-grow");
        thing_tools(s,list);
        photo_controls(s,list);
        review(s,list);
        kinds(s,list);
        add_child(list,"Label","","jage-row--primary","In This Network");
        for (const auto& span : st.drawing->network.stretches) {
            const auto& span_id = str(span,"id");
            const auto& on = str(span,"on");
            const auto* way = st.drawing->way(on);
            const auto& type = str(span,"as");
            std::string title = type == "bridge" ? "Bridge" : type == "tunnel" ? "Tunnel" :
                type == "wall" ? "Wall" : "Section";
            title += "  "+way_title(st,on,true);
            if (way) title += "  "+point_title(st,*way,str(span,"from"))+" / "+point_title(st,*way,str(span,"to"));
            auto& entry = button(list,"road-span-"+span_id,title,st.stretch == span_id);
            entry.set_attribute("tooltip",span_id+" / "+on+" / "+str(span,"from")+" / "+str(span,"to"));
            entry.on_click =
                [&s,span](Element&){
                    auto& now = road_window::state(s);
                    select(s,now.drawing->place(Object{{"on",str(span,"on")}}),true);
                    now.stretch = str(span,"id");
                };
        }
        for (const auto& w : st.drawing->network.ways) {
            auto& entry = button(list,"road-way-"+w.id,way_title(st,w,false),st.selected.way == w.id);
            entry.set_attribute("tooltip",w.id);
            entry.on_click = [&s,id = w.id](Element&){
                select(s,road_window::state(s).drawing->place(Object{{"on",id}}),true);
            };
        }
    }
};
}  // namespace

std::unique_ptr<Panel> make_panel() { return std::make_unique<RoadsPanel>(); }

bool scene(Session& s, Element& root) {
    auto& st = road_window::state(s);
    if (!st.top || !st.drawing || s.playing()) return false;
    auto& tools = bar(root);
    button(tools,"road-back","Back to Scene").on_click = [&s](Element&){ (void)s.run("roads.top"); };
    tool_bar(s,tools);
    auto& map = add_child(root,st.show && st.photograph ? "Image" : "VisualElement","road-map","jage-road-map");
    if (st.photograph && st.show) map.set_attribute("src","roadplan:ground");
    drop_objects(s,map);
    map.set_takes_wheel(true);
    map.on_paint = [&s](Element& e, ui::DrawList& out, const Rect& box){ paint(s,e,out,box); };
    map.on_pointer = [&s](Element& e, const ui::PointerEventRef& ev){ pointer(s,e,ev); };
    return true;
}

bool inspector(Session& s, Element& root) {
    auto& st = road_window::state(s);
    if (!st.top || !st.drawing || s.playing()) return false;
    const auto& h = st.selected;
    auto& list = add_child(root,"ScrollView","road-inspector","jage-grow");
    std::string title = h.id.empty() ? "Roads" : way_title(st,h.way);
    if (const auto it = st.drawing->responses.find(h.id); it != st.drawing->responses.end()) title = it->second.title;
    else if (h.node) title = node_title(st,h.id)+"  "+title;
    else if (const auto* road = st.drawing->way(h.way); road && h.id.starts_with(h.way+"."))
        title += "  "+point_title(st,*road,std::string_view(h.id).substr(h.way.size()+1));
    add_child(list,"Label","road-title","jage-row--primary jage-road-single",title).set_attribute("tooltip",h.id);
    if (thing_inspector(s,list)) return true;
    take(s,list);
    const auto* w = st.drawing->way(h.way);
    if (w) {
        properties(s,list,*w);
        for (const auto& [key,edges] : w->extra) if (key == "kerbs") for (const auto* side : {"left","right"}) {
            std::string text;
            for (const auto& edge : edges.as_array()) if (str(edge,"side") == side) {
                if (text.empty()) text = std::string(std::string_view(side) == "left" ? "Left" : "Right")+": ";
                else text += "   /   ";
                text += distance_text(field(edge,"from").as_double())+", "+evidence(edge);
            }
            if (!text.empty()) add_child(list,"Label",std::string("road-edge-")+side,"jage-row jage-road-single",text).set_attribute("tooltip",text);
        }
    }
    for (const auto& area : st.drawing->network.areas) if (str(area,"node") == h.id) {
        const auto& corners = field(area,"surveyCorners").as_array();
        for (const auto& c : corners) {
            const auto& key = str(c,"pair");
            add_child(list,"Label","","jage-row jage-road-single",corner_title(st,key)+"  "+evidence(c)).set_attribute("tooltip",key);
        }
    }
    return true;
}
}  // namespace jage::editor::road_window
