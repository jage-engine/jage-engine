#include "road_window.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace jage::editor::road_window {
namespace {
using Answer = roads::RoadAnswer;
constexpr std::array<const char*,7> names{"Auto","Round","Island","Split","Narrow","StepBack","Stand"};
constexpr std::array<const char*,7> titles{"By itself","Rounded kerb","Traffic island","Split the lanes","Narrow the road","Shift the road","Leave the road unchanged"};
Value add(Value v) { return Object{{"op","add"},{"list","things"},{"value",std::move(v)}}; }
Value set(const std::string& id, Value values) { return Object{{"op","set"},{"on",id},{"set",std::move(values)}}; }
Value change(const Drawing& d, const std::string& id, bool row, Value values) {
    if (const auto it = d.objects.find(id); it != d.objects.end()) {
        for (const auto& t : d.network.things) if (str(t,"tag") == it->second.tag) return set(str(t,"id"),std::move(values));
        values.set("tag",it->second.tag);
    } else {
        const auto slash = id.find('/');
        if (row || slash == std::string::npos) return set(id.substr(0,slash),std::move(values));
        if (const auto* part = d.part(id)) return set(str(*part,"id"),std::move(values));
        values.set("part",id);
    }
    values.set("id",roads::hand_id('t'));
    return add(std::move(values));
}
std::string number(double v) { return core::json::shortest_number(std::round(v*1000)/1000); }
using Apply = std::function<void(double)>;
void metric(Element& list, const std::string& id, const std::string& title, double v, const Apply& apply, std::string_view help = {}) {
    auto& line = bar(list);
    auto& label = add_child(line,"Label","","jage-field__label",title);
    auto& box = add_child(line,"TextField","road-foot-"+id,"jage-grow",number(v));
    if (!help.empty()) {
        label.set_picking(true);
        label.set_attribute("tooltip",help);
        box.set_attribute("tooltip",help);
    }
    box.on_confirm = [apply,v](Element& el) {
        double n = 0;
        if (core::json::read_number(el.text(),n) && std::isfinite(n)) apply(n);
        else el.set_text(number(v));
    };
}
void row_fields(Session& s, Element& list, const Value& row, const std::string& id) {
    auto& st = state(s);
    const auto& d = *st.drawing;
    auto& ways = add_child(list,"Dropdown","road-row-way","jage-row");
    std::string choices;
    std::vector<std::string> ids;
    const auto on = str(row,"on");
    std::size_t selected = 0;
    for (const auto& [key,line] : d.lines) {
        if (!ids.empty()) choices += ",";
        if (key == on) selected = ids.size();
        auto name = way_title(st,key,true);
        std::replace(name.begin(),name.end(),',',' ');
        choices += name;
        ids.push_back(key);
    }
    ways.set_attribute("choices",choices);
    ways.set_selected_index(selected);
    ways.set_attribute("tooltip",on);
    const auto apply = [&s,id,row](const std::string& key, double n, const std::string& way) {
        auto& current = state(s);
        if (id.empty()) {
            if (key == "from") current.start = n;
            else if (key == "every") current.every = n;
            else if (key == "pair") current.separation = n;
            else current.along = way;
            s.touch("roads");
            return;
        }
        auto next = row;
        if (key == "on" || key == "from") {
            const auto it = current.drawing->lines.find(way);
            if (it == current.drawing->lines.end() || n < 0 || n > it->second.length()) {
                current.message = "Choose a starting distance on this road";
                s.touch("roads");
                return;
            }
            next.set("on",way);
            next.set("from",roads::write_place(it->second.place(n)));
        } else if (key == "pair" && n == 0) next.erase("pair");
        else next.set(key,n);
        edit(s,set(id,Object{{"row",next}}));
    };
    double start = st.start;
    const auto line = d.lines.find(on);
    if (!id.empty() && line != d.lines.end()) {
        if (const auto place = roads::parse_place(str(row,"from"))) start = line->second.metres(*place).value_or(0);
    }
    ways.on_change = [ids,apply,start](Element& el) {
        if (el.selected_index() < ids.size()) apply("on",start,ids[el.selected_index()]);
    };
    metric(list,"from","Start (m)",start,[apply,on](double n){ apply("from",n,on); });
    metric(list,"every","Distance (m)",field(row,"every").as_double(),[apply](double n){ apply("every",n,{}); });
    metric(list,"pair","Pair (0 for one)",field(row,"pair").as_double(),[apply](double n){ apply("pair",n,{}); });
}

void sketch(Element& el, Answer answer) {
    el.on_paint = [answer](Element& e,ui::DrawList& out,const Rect& r) {
        const auto c = token(e,"--fg"), mark = token(e,"--accent");
        const auto x = r.x+r.width-26, y = r.y+r.height*0.5f;
        const float h = std::min(6.f,r.height*0.27f);
        for (float sign : {-1.f,1.f}) {
            const float edge = y+sign*h;
            const float shift = answer == Answer::Island || answer == Answer::Split ? sign*2 :
                answer == Answer::StepBack || (sign < 0 && answer == Answer::Narrow) ? 4 : 0;
            out.line(x-19,edge,x-5,edge+shift,1,c);
            out.line(x-5,edge+shift,x+5,edge+shift,1,c);
            out.line(x+5,edge+shift,x+19,edge,1,c);
            if (answer == Answer::Island || answer == Answer::Split || answer == Answer::Round) {
                const float length = answer == Answer::Split ? 16.f : 6.f;
                const float centre = answer == Answer::Round ? y-h : y;
                out.line(x-length,centre,x,centre+sign*3,1,c);
                out.line(x,centre+sign*3,x+length,centre,1,c);
            }
        }
        const float side = answer == Answer::Narrow || answer == Answer::StepBack || answer == Answer::Round ? -h : 0;
        out.rect({x-1.5f,y+side-1.5f,3,3},mark);
    };
}
}  // namespace

Value move_foot(const Drawing& d, const roads::Thing& t, XZ to) {
    if (!t.id.contains('/')) return Object{{"op","move"},{"on",t.id},{"at",pair(to)}};
    const auto dx = to.x-t.at.x, dz = to.z-t.at.z;
    const XZ shift{t.offset.x+dx*t.forward.z-dz*t.forward.x,t.offset.z+dx*t.forward.x+dz*t.forward.z};
    return change(d,t.id,false,Object{{"offset",pair(shift)}});
}

void place_thing(Session& s, XZ at) {
    auto& st = state(s);
    const auto id = roads::hand_id('t');
    Value v = Object{{"id",id},{"shape",Object{{"round",0.5}}}};
    const bool row = st.tool == "row";
    if (row) {
        const auto& lines = st.drawing->lines;
        const auto it = lines.find(st.along);
        if (it == lines.end() || st.start < 0 || st.start > it->second.length() || st.every <= 0 || st.separation < 0) {
            st.message = "Choose a road, a starting point on it and a positive spacing";
            s.touch("roads");
            return;
        }
        Value settings = Object{{"on",st.along},{"from",roads::write_place(it->second.place(st.start))},{"every",st.every}};
        if (st.separation > 0) settings.set("pair",st.separation);
        v.set("row",std::move(settings));
    } else v.set("at",pair(at));
    st.selected = {row ? id+"/0" : id,{},at};
    st.whole_row = row;
    st.tool = "move";
    edit(s,add(std::move(v)));
}

void thing_tools(Session& s, Element& parent) {
    auto& st = state(s);
    if (st.tool == "row") {
        add_child(parent,"Label","","jage-row--primary","Pillar Row");
        const auto& lines = st.drawing->lines;
        if (!lines.contains(st.along) && !lines.empty()) st.along = lines.contains(st.selected.way) ? st.selected.way : lines.begin()->first;
        row_fields(s,parent,Object{{"on",st.along},{"every",st.every},{"pair",st.separation}},{});
        button(parent,"road-row-place","Place row").on_click = [&s](Element&){ place_thing(s,{}); };
    }
    std::size_t row_number = 0;
    for (const auto& v : st.drawing->network.things) {
        const auto id = str(v,"id");
        if (field(v,"omit").as_bool()) {
            const auto& part = str(v,"part");
            const auto* row = st.drawing->thing(part.substr(0,part.find('/')));
            auto title = std::string("Restore ")+pillar_title(part);
            if (row) title += " on "+way_title(st,str(field(*row,"row"),"on"),true);
            auto& restore = button(parent,"road-restore-"+id,title);
            restore.set_attribute("tooltip",part);
            restore.on_click =
                [&s,id](Element&){ edit(s,set(id,Object{{"omit",nullptr}})); };
        }
        if (!v.find("row")) continue;
        const auto title = std::string("Pillar Row ")+std::to_string(++row_number)+
                           " on "+way_title(st,str(field(v,"row"),"on"),true);
        auto& entry = button(parent,"road-row-"+id,title);
        entry.set_attribute("tooltip",id);
        entry.on_click = [&s,id](Element&){
            auto& current = state(s);
            for (const auto& t : current.drawing->review.feet) if (t.id.starts_with(id+"/")) {
                select(s,{t.id,{},t.at},true);
                current.whole_row = true;
                break;
            }
        };
    }
}

bool thing_inspector(Session& s, Element& parent) {
    auto& st = state(s);
    const auto& d = *st.drawing;
    const auto id = st.selected.id;
    const auto* t = d.foot(id);
    if (!t) return false;
    const auto& response = d.responses.at(id);
    add_child(parent,"Label","","jage-dim","x "+number(t->at.x)+"   z "+number(t->at.z)+"   y "+number(response.height));
    const auto slash = id.find('/');
    const auto base = id.substr(0,slash);
    const bool member = slash != std::string::npos;
    const bool whole = member && st.whole_row;
    const auto* v = d.thing(base);
    const auto object = d.objects.find(id);
    const bool instance = object != d.objects.end();
    if (member && v) {
        auto& tools = bar(parent);
        const auto choose = [&s](bool row){ state(s).whole_row = row; s.touch("roads"); };
        button(tools,"road-whole","Pillar Row",whole).on_click = [choose](Element&){ choose(true); };
        button(tools,"road-one","This foot",!whole).on_click = [choose](Element&){ choose(false); };
        if (whole) row_fields(s,parent,field(*v,"row"),base);
        else if (const auto* patch = d.part(id)) {
            button(parent,"road-inherit","Use the row's values").on_click =
                [&s,key = str(*patch,"id")](Element&){ edit(s,Object{{"op","remove"},{"on",key}}); };
        }
    }
    const auto current = [&s,source = st.drawing,id,instance] {
        return !instance || current_object(s,*source,source->objects.at(id));
    };
    const auto apply = [&s,id,whole,current](Value values){
        if (current()) edit(s,change(*state(s).drawing,id,whole,std::move(values)));
    };
    const auto own = [&](const std::string& key) -> std::string {
        if (!instance || object->second.baseline.is_null()) return {};
        const auto& obj = object->second;
        return core::json::write(field(obj.needs,key)) == core::json::write(field(obj.baseline,key)) ?
            " (prefab)" : " (own)";
    };
    const auto prop = [&s,current,entity = instance ? object->second.entity : std::string{}](const std::string& key,Value value) {
        if (!current()) return;
        (void)s.run("roads.object",Object{{"id",entity},{"field",key},{"value",std::move(value)}});
    };
    if (instance) {
        add_child(parent,"Label","","jage-row--primary","Road settings");
        add_child(parent,"Label","","jage-dim","Tag"+own("tag"));
        auto& tag = add_child(parent,"TextField","road-foot-tag","jage-row",str(object->second.needs,"tag"));
        tag.on_confirm = [prop](Element& el){ prop("tag",el.text()); };
    }
    if (member && !whole) {
        metric(parent,"left","Left (m)",t->offset.x,[apply,z = t->offset.z](double x){ apply(Object{{"offset",Array{x,z}}}); });
        metric(parent,"forward","Forward (m)",t->offset.z,[apply,x = t->offset.x](double z){ apply(Object{{"offset",Array{x,z}}}); });
        button(parent,"road-omit","Omit this foot").on_click = [apply](Element&){ apply(Object{{"omit",true}}); };
    }
    const auto base_value = [&](const char* key,double fallback) {
        return whole && v ? (v->find(key) ? field(*v,key).as_double() : 0.) : fallback;
    };
    if (!instance) metric(parent,"lift","Lift (m)",base_value("lift",t->lift),
        [apply](double n){ apply(Object{{"lift",n}}); });
    const auto shape = whole && v ? field(*v,"shape") : instance ? field(object->second.placed,"shape") :
        member && d.part(id) && d.part(id)->find("shape") ? field(*d.part(id),"shape") : v ? field(*v,"shape") : Value{};
    auto& shapes = bar(parent);
    button(shapes,"road-circle","Circle",shape.find("round") != nullptr).on_click =
        [apply](Element&){ apply(Object{{"shape",Object{{"round",0.5}}}}); };
    button(shapes,"road-box","Block",shape.find("box") != nullptr).on_click =
        [apply](Element&){ apply(Object{{"shape",Object{{"box",Array{1,1}}}}}); };
    if (const auto* radius = shape.find("round"))
        metric(parent,"radius","Radius (m)",radius->as_double(),[apply](double n){ apply(Object{{"shape",Object{{"round",n}}}}); });
    if (const auto* box = shape.find("box")) {
        const auto size = position(*box);
        metric(parent,"width","Width (m)",size.x,[apply,size](double n){ apply(Object{{"shape",Object{{"box",Array{n,size.z}}}}}); });
        metric(parent,"depth","Depth (m)",size.z,[apply,size](double n){ apply(Object{{"shape",Object{{"box",Array{size.x,n}}}}}); });
    }
    add_child(parent,"Label","","jage-dim","Custom outline [x,z] points");
    auto& line = add_child(parent,"TextField","road-foot-line","jage-row",shape.find("line") ? core::json::write(field(shape,"line")) : "");
    line.on_confirm = [apply,&s](Element& el) {
        Value points;
        core::json::ParseError error;
        if (core::json::parse(el.text(),points,error)) apply(Object{{"shape",Object{{"line",points}}}});
        else { state(s).message = "Enter a list of points"; s.touch("roads"); }
    };
    metric(parent,"turn","Turn (degrees)",base_value("turn",t->turn),[apply](double n){ apply(Object{{"turn",n}}); });
    const bool building = whole && v ? field(*v,"building").as_bool() : t->building;
    button(parent,"road-building","House or wall",building).on_click =
        [apply,building](Element&){ apply(Object{{"building",!building}}); };
    const auto needs = whole && v ? field(*v,"needs") : Value{};
    const auto ask = [instance,prop,apply](const std::string& key, Value value) {
        if (instance) prop(key,std::move(value));
        else apply(Object{{"needs",Object{{key,std::move(value)}}}});
    };
    metric(parent,"clear","Road clearance (m)"+own("clear"),whole ?
        (needs.find("clear") ? field(needs,"clear").as_double() : 0.25) : t->clear,[ask](double n){ ask("clear",n); },
        "Minimum gap between the object and the edge of the road, in metres.");
    metric(parent,"lane","Lane width (m)"+own("lane"),whole ?
        (needs.find("lane") ? field(needs,"lane").as_double() : 2.75) : t->lane,[ask](double n){ ask("lane",n); },
        "Minimum width of a lane left for traffic to pass the object, in metres.");
    add_child(parent,"Label","road-reaction","jage-row--primary","How the road reacts"+own("answer"));
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto answer = static_cast<Answer>(i);
        const auto key = std::string(roads::answer_name(answer));
        const bool on = whole ? (needs.find("answer") ? str(needs,"answer") == key : i == 0) : t->answer == answer;
        std::string title = titles[i];
        if (on && answer == Answer::Auto && !response.answer.empty()) title += ": "+response.answer;
        auto& item = button(parent,"road-answer-"+key,title,on);
        item.on_click = [ask,key,i,instance](Element&){ ask("answer",instance ? std::string(names[i]) : key); };
        sketch(item,answer);
    }
    for (const auto& reason : response.reasons) {
        const auto style = reason.level == roads::Level::info ? "jage-row jage-road-finding" : "jage-hint jage-road-finding";
        add_child(parent,"Label","",style,finding_text(st,reason)).set_attribute("tooltip",reason.measure.way);
    }
    if (!member && !instance) button(parent,"road-remove","Remove thing").on_click =
        [&s,id](Element&){ edit(s,Object{{"op","remove"},{"on",id}}); };
    return true;
}
}  // namespace jage::editor::road_window
