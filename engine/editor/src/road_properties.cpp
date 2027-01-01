#include "road_window.hpp"

#include <algorithm>
#include <cmath>

#include "jage/roads/street.hpp"

namespace jage::editor::road_window {
namespace {
using Apply = std::function<void(Value)>;
Element& section(Element& parent, const char* title) {
    auto& card = add_child(parent,"VisualElement","","jage-inspector-entity");
    add_child(card,"Label","","jage-row jage-row--primary",title);
    return card;
}
void set(Session& s, const std::string& id, Object values) {
    edit(s,Object{{"op","set"},{"on",id},{"set",std::move(values)}});
}

Element& row(Element& card, const std::string& id, std::string_view title, bool changed, const Apply& apply, bool corner = false) {
    auto& r = bar(card);
    if (changed) {
        auto& dot = button(r,"road-reset-"+id,"●");
        dot.add_class("jage-field__label--override");
        dot.set_attribute("tooltip","Set back to the kind");
        dot.on_click = [apply](Element&){ apply({}); };
    }
    auto& label = add_child(r,"Label","road-label-"+id,corner ? "jage-grow jage-road-single jage-dim" : "jage-field__label",title);
    if (corner) label.set_attribute("tooltip",std::string(title)+"  "+id);
    return r;
}
Element& number(Element& card, const std::string& id, std::string_view title, double value, bool changed, const Apply& apply) {
    const bool corner = id.contains('|');
    auto& r = row(card,id,title,changed,apply,corner);
    const auto text = core::json::shortest_number(std::round(value*1000)/1000);
    auto& field_box = add_child(r,"TextField","road-number-"+id,corner ? "jage-road-radius" : "jage-grow",text);
    field_box.on_confirm = [apply,text](Element& e) {
        double n = 0;
        if (core::json::read_number(e.text(),n) && std::isfinite(n)) apply(n);
        else e.set_text(text);
    };
    return field_box;
}
void choice(Element& card, const std::string& id, const char* title, const std::string& value,
            bool changed, std::vector<std::string> options, const Apply& apply, const std::vector<std::string>& labels = {}) {
    auto& r = row(card,id,title,changed,apply);
    auto& box = add_child(r,"Dropdown","road-choice-"+id,"jage-grow");
    std::string list;
    std::size_t selected = 0;
    for (std::size_t i = 0; i < options.size(); ++i) {
        if (i) list += ",";
        list += labels.empty() ? options[i] : labels[i];
        if (options[i] == value) selected = i;
    }
    box.set_attribute("choices",list);
    box.set_selected_index(selected);
    if (id == "from" || id == "to" || id == "kind") box.set_attribute("tooltip",value);
    box.on_change = [options = std::move(options),apply](Element& e){
        if (e.selected_index() < options.size()) apply(options[e.selected_index()]);
    };
}

struct Stretch {
    std::string way, from, to;
    Value span;
    void change(Session& s, std::string key, Value value, bool street = false) const {
        auto& st = state(s);
        const auto& id = str(span,"id");
        Value changed = span;
        if (id.empty()) changed = Object{{"id",roads::hand_id('s')},{"on",way},{"from",from},{"to",to}};
        const bool structure = key == "as" || key == "platform";
        Value options = field(changed,"set");
        Value style = field(options,"street");
        auto put = [](Value& obj, const std::string& name, const Value& v) {
            if (v.is_null()) obj.erase(name);
            else obj.set(name,v);
        };
        if (structure) put(changed,key,value);
        else {
            if (street) {
                put(style,key,value);
                put(options,"street",style.as_object().empty() ? Value{} : style);
            } else put(options,key,value);
            put(changed,"set",options.as_object().empty() ? Value{} : options);
        }
        st.stretch = str(changed,"id");
        if (id.empty()) edit(s,Object{{"op","add"},{"list","stretches"},{"value",changed}});
        else if (changed.as_object().size() == 4 && !changed.find("set") && !changed.find("as")) {
            st.stretch.clear();
            edit(s,Object{{"op","remove"},{"on",id}});
        } else {
            const auto* name = structure ? key.c_str() : "set";
            set(s,id,{{name,field(changed,name)}});
        }
    }
};

Stretch range(Session& s, Element& card, const roads::Way& w) {
    auto& st = state(s);
    Stretch span{w.id,w.points.front().id,w.points.back().id,{}};
    if (st.range_way == w.id && !st.from.empty() && !st.to.empty()) { span.from = st.from; span.to = st.to; }
    for (const auto& v : st.drawing->network.stretches) {
        if (str(v,"on") != w.id) continue;
        if (str(v,"id") == st.stretch || (str(v,"from") == span.from && str(v,"to") == span.to && !v.find("kerb") && !v.find("strip"))) {
            span.span = v;
            span.from = str(v,"from");
            span.to = str(v,"to");
            if (str(v,"id") == st.stretch) break;
        }
    }
    std::vector<std::string> marks, titles;
    const auto mark = [&](const std::string& id) {
        marks.push_back(id);
        titles.push_back(point_title(st,w,id));
    };
    for (const auto& p : w.points) mark(p.id);
    for (const auto& id : {span.from,span.to})
        if (std::find(marks.begin(),marks.end(),id) == marks.end()) mark(id);
    for (const bool first : {true,false}) {
        choice(card,first ? "from" : "to",first ? "From" : "To",
               first ? span.from : span.to,false,marks,[&s,span,first](Value v){
            auto& now = state(s);
            const auto& line = now.drawing->lines.at(span.way);
            auto a = first ? v.as_string() : span.from;
            auto b = first ? span.to : v.as_string();
            const auto start = roads::parse_place(a), end = roads::parse_place(b);
            if (!start || !end || a == b) return;
            if (line.metres(*start) > line.metres(*end)) std::swap(a,b);
            now.from = a;
            now.to = b;
            now.range_way = span.way;
            now.stretch.clear();
            s.touch("roads");
        },titles);
    }
    if (!span.span.is_null()) take(s,card,str(span.span,"id"));
    return span;
}

void railway(Session& s, Element& list, const roads::Way& w, const roads::Kind& kind) {
    const auto& st = state(s);
    const auto& d = *st.drawing;
    auto& track = section(list,"Railway");
    for (const auto& problem : d.rail_checks)
        add_child(track,"Label","","jage-dim",problem.sentence);
    Value rail = field(Value(w.extra),"rail");
    Value defaults = field(Value(kind.extra),"rail");
    const auto update = [&s,rail,id = w.id](const char* key, Value v) {
        Value changed = rail;
        if (v.is_null()) changed.erase(key);
        else changed.set(key,v);
        set(s,id,{{"rail",changed.as_object().empty() ? Value{} : changed}});
    };
    const auto setting = [&](const char* key, const char* label, double base) {
        const auto* x = rail.find(key);
        const auto* inherited = defaults.find(key);
        number(track,key,label,x ? x->as_double() : inherited ? inherited->as_double() : base,x != nullptr,
               [update,key](Value v) { update(key,v); });
    };
    setting("gauge","Gauge (m)",1.435);
    setting("cant","Cant limit (m)",0.15);
    setting("ease","Transition (m)",30);
    setting("sleeper","Sleepers (m)",0.6);
    setting("joint","Rail joints (m)",25);
    const auto toggle = [&](const char* key, const char* label, bool base = false) {
        const bool on = rail.find(key) ? field(rail,key).as_bool() : defaults.find(key) ? field(defaults,key).as_bool() : base;
        choice(track,key,label,on ? "on" : "off",rail.find(key) != nullptr,{"off","on"},
            [update,key](Value v) { update(key,v.is_null() ? Value{} : Value(v.as_string() == "on")); },{"Off","On"});
    };
    toggle("overhead","Contact wire",std::any_of(kind.strips.begin(),kind.strips.end(),[](const auto& strip){ return strip.type == "overhead"; }));
    toggle("wooden","Wooden sleepers");
    toggle("suspended","Suspended");
    toggle("closed","Gates down");
    if (w.from.find("on")) toggle("divertFrom","Divert at start");
    if (w.to.find("on")) toggle("divertTo","Divert at end");
    if (w.from.is_null()) toggle("bufferFrom","Start buffer");
    if (w.to.is_null()) toggle("bufferTo","End buffer");
    auto& train = section(list,"Train");
    const Value service = field(rail,"train");
    const bool active = !service.is_null();
    button(train,"road-train",active ? "Remove train" : "Add train").on_click = [update,active](Element&) {
        update("train",active ? Value{} : Value(Object{{"cars",1},{"speed",60}}));
    };
    if (active) {
        const auto change = [service,update](const char* key, Value v) {
            Value out = service;
            if (std::string_view(key) == "cars" && v.as_double() >= 1 && v.as_double() <= 65536 && std::floor(v.as_double()) == v.as_double())
                v = static_cast<int>(v.as_double());
            out.set(key,v);
            update("train",out);
        };
        const auto control = [&](const char* key, const char* title, double fallback) {
            number(train,key,title,service.find(key) ? field(service,key).as_double() : fallback,false,
                   [change,key](Value v) { change(key,v); });
        };
        control("cars","Cars",1);
        control("speed","Speed (km/h)",60);
        control("dwell","Dwell (s)",15);
        const auto stops = service.find("stops") ? core::json::write(field(service,"stops")) : "[]";
        auto& r = row(train,"stops","Stops (m)",false,{});
        auto& box = add_child(r,"TextField","road-stops","jage-grow",stops);
        box.set_attribute("tooltip","Increasing distances from departure, for example [120,350]");
        box.on_confirm = [change,stops,&s](Element& e) {
            Value v;
            core::json::ParseError error;
            if (core::json::parse(e.text(),v,error) && v.type() == core::json::Type::Array) change("stops",v);
            else {
                e.set_text(stops);
                state(s).message = "Give stops in metres, for example [120,350].";
                s.touch("roads");
            }
        };
    }
    number(train,"preview","Preview (s)",st.rail_seconds,false,[&s](Value v) {
        (void)s.run("roads.train",Object{{"seconds",v}});
    });
}

void platform_controls(Session& s, Element& list, const Stretch& span) {
    auto& card = section(list,"Platform");
    const Value platform = field(span.span,"platform");
    const auto change = [&s,span,platform](const char* key, Value v) {
        Value edge = platform;
        edge.set(key,v);
        span.change(s,"platform",v.as_string() == "none" ? Value{} : edge);
    };
    choice(card,"platform","Side",platform.is_null() ? "none" : str(platform,"side"),false,
           {"none","left","right","both"},[change](Value v){ change("side",v); },{"None","Left","Right","Both"});
    if (platform.is_null()) return;
    number(card,"platform-height","Height (m)",platform.find("height") ? field(platform,"height").as_double() : 0.55,
           false,[change](Value v){ change("height",v); });
    number(card,"platform-distance","Offset (m)",platform.find("distance") ? field(platform,"distance").as_double() : 1.7,
           false,[change](Value v){ change("distance",v); });
}

void junction(Session& s, Element& list, const roads::Way& w) {
    const auto& st = state(s);
    const auto& d = st.drawing->network;
    auto& card = section(list,"Junction");
    bool found = false;
    for (const auto& node : d.nodes) {
        const auto& id = str(node,"id");
        if (id != st.selected.id && id != w.from.as_string() && id != w.to.as_string()) continue;
        found = true;
        add_child(card,"Label","","jage-dim",node_title(st,id)).set_attribute("tooltip",id);
        choice(card,"junction-"+id,"Type",str(node,"as"),false,{"junction","roundabout"},
               [&s,id](Value v){ set(s,id,{{"as",v}}); },{"Junction","Roundabout"});
        if (str(node,"as") == "roundabout") {
            const auto& settings = field(node,"set");
            number(card,"across-"+id,"Diameter (m)",settings.find("across") ? field(settings,"across").as_double() : 20,
                   settings.find("across") != nullptr,[&s,id,settings](Value v) {
                       Value out = settings;
                       if (v.is_null()) out.erase("across"); else out.set("across",v);
                       set(s,id,{{"set",out}});
                   });
        }
    }
    for (const auto& area : d.areas) {
        const auto& holds = field(area,"holds").as_array();
        if (std::none_of(holds.begin(),holds.end(),[&](const Value& end){ return end.as_string().starts_with(w.id+"."); })) continue;
        found = true;
        const auto& id = str(area,"id");
        const auto& waits = field(area,"waits").as_array();
        const bool waits_here = std::any_of(waits.begin(),waits.end(),[&](const Value& v){ return v.as_string() == w.id; });
        button(card,"road-wait-"+id,"This way waits",waits_here).on_click =
            [&s,id,waits,waits_here,way = w.id](Element&) {
                auto updated = waits;
                if (waits_here) std::erase_if(updated,[&](const Value& v){ return v.as_string() == way; });
                else updated.emplace_back(way);
                set(s,id,{{"waits",updated}});
            };
        const auto& corners = field(area,"corners");
        add_child(card,"Label","","jage-dim","Kerb radius (m)");
        for (std::size_t i = 0; i < holds.size(); ++i) {
            const auto owner = [](const Value& v){ return v.as_string().substr(0,v.as_string().find('.')); };
            const auto a = owner(holds[i]), b = owner(holds[(i+1)%holds.size()]);
            if (a != w.id && b != w.id) continue;
            const auto key = a+"|"+b;
            const auto* radius = corners.find(key);
            auto& box = number(card,key,corner_title(st,key),radius ? radius->as_double() : 6.,radius != nullptr,
                   [&s,id,key,corners](Value v){
                       Value out = corners;
                       if (v.is_null()) out.erase(key); else out.set(key,v);
                       set(s,id,{{"corners",out.as_object().empty() ? Value{} : out}});
                   });
            box.set_attribute("tooltip",key);
            box.on_focus = [&s,id,key](Element&){
                auto& now = state(s);
                now.corner_area = id;
                now.corner_pair = key;
                now.corner_changed = true;
            };
            box.on_blur = [&s,id,key](Element&){
                auto& now = state(s);
                if (now.corner_area != id || now.corner_pair != key) return;
                now.corner_area.clear();
                now.corner_pair.clear();
                now.corner_changed = true;
            };
        }
        take(s,card,id);
    }
    if (!found) {
        const auto& line = st.drawing->lines.at(w.id);
        int mouths = 0;
        for (const auto& branch : d.ways) for (bool start : {true,false}) {
            const auto& end = start ? branch.from : branch.to;
            if (str(end,"on") != w.id) continue;
            const auto place = roads::parse_place(str(end,"at"));
            if (!place) continue;
            ++mouths;
            const auto m = line.metres(*place).value_or(0);
            const auto ref = branch.id+(start ? ".from" : ".to");
            auto& mouth = button(card,"road-mouth-"+ref,way_title(st,branch.id,true)+"   "+core::json::shortest_number(m)+" m");
            mouth.set_attribute("tooltip",ref);
            mouth.on_click =
                [&s,at = line.at(m).position](Element&){
                    state(s).map.centre = at;
                    s.touch("roads");
                };
        }
        if (!mouths) add_child(card,"Label","","jage-dim","Join an end to a road.");
    }
}
}  // namespace

void properties(Session& s, Element& list, const roads::Way& w) {
    const auto& st = state(s);
    const auto& d = *st.drawing;
    const auto* kind = roads::find_kind(w.kind,d.kinds);
    if (!kind || !d.lines.contains(w.id)) return;
    auto& cross = section(list,"Section");
    std::vector<std::string> names;
    for (const auto& k : roads::ready_kinds()) names.push_back(k.name);
    for (const auto& k : d.kinds) if (!roads::find_kind(k.name)) names.push_back(k.name);
    std::vector<std::string> titles;
    for (const auto& name : names) titles.push_back(kind_title(name));
    choice(cross,"kind","Kind",w.kind,false,names,[&s,id = w.id](Value v){ set(s,id,{{"kind",v}}); },titles);
    if (w.id != st.selected.id) take(s,cross,w.id);
    const auto& line = d.lines.at(w.id);
    for (const auto& p : w.points) if (w.id+"."+p.id == st.selected.id) {
        const auto sample = line.at(line.metres({p.id,0}).value_or(0));
        for (const auto* key : {"y","l","r"}) {
            const bool height = *key == 'y', left = *key == 'l';
            const auto title = height ? "Height (m)" : left ? "Left (m)" : "Right (m)";
            number(cross,key,title,height ? sample.height : left ? sample.left : sample.right,
                   height ? p.y.has_value() || p.lift.has_value() : (left ? p.l : p.r).has_value(),
                   [&s,id = st.selected.id,key,height](Value v){
                       Object fields{{key,v}};
                       if (height) fields.emplace_back("lift",nullptr);
                       set(s,id,std::move(fields));
                   });
        }
    }
    const bool train = std::any_of(kind->strips.begin(),kind->strips.end(),[](const auto& strip){ return strip.use == "rail"; });
    if (train) railway(s,list,w,*kind);
    if (w.points.size() < 2) { junction(s,list,w); return; }
    const auto span = range(s,cross,w);
    const auto& options = field(span.span,"set");
    const auto& street = field(options,"street");
    const Value defaults(kind->extra);
    const auto numeric = [&](Element& card, const char* key, const char* label, double base, bool style = false) {
        const auto* current = (style ? street : options).find(key);
        const auto* inherited = (style ? field(defaults,"street") : defaults).find(key);
        const double value = current ? current->as_double() : inherited ? inherited->as_double() : base;
        number(card,key,label,value,current != nullptr,[&s,span,key,style](Value v){ span.change(s,key,v,style); });
    };
    if (train) platform_controls(s,list,span);
    else {
        numeric(cross,"speed","Speed (km/h)",kind->speed);
        numeric(cross,"fall","Crossfall",kind->fall);
    }
    auto& ground = section(list,"Ground");
    numeric(ground,"cut","Open cut",kind->cut);
    numeric(ground,"fill","Slope of fill",kind->fill);
    numeric(ground,"wall","Wall from (m)",kind->wall);
    auto& structure = section(list,"Bridge and Tunnel");
    auto& buttons = bar(structure);
    for (const auto* type : {"ground","bridge","tunnel","wall"}) {
        const auto label = std::string_view(type) == "bridge" ? "Bridge" :
            std::string_view(type) == "tunnel" ? "Tunnel" : std::string_view(type) == "wall" ? "Wall" : "Ground";
        const bool on = str(span.span,"as") == type;
        button(buttons,std::string("road-as-")+type,label,on).on_click =
            [&s,span,type,on](Element&){ span.change(s,"as",on ? Value{} : Value(type)); };
    }
    numeric(structure,"bridge","Bridge from (m)",kind->bridge);
    numeric(structure,"tunnel","Tunnel from (m)",kind->tunnel);
    const auto inherited = [&](const char* key, const char* fallback) -> std::string {
        if (options.find(key)) return str(options,key);
        return defaults.find(key) ? str(defaults,key) : std::string(fallback);
    };
    const auto build = inherited("bridgeKind","slab");
    const auto rail = inherited("railing",build == "timber" ? "fence" : build == "stone-arch" ? "wall" : "guard-rail");
    if (str(span.span,"as") == "bridge") {
        choice(structure,"bridgeKind","Build",build,options.find("bridgeKind") != nullptr,
               {"slab","beams","stone-arch","timber","steel-beams"},[&s,span](Value v){ span.change(s,"bridgeKind",v); },
               {"Slab","Beams","Stone arch","Timber","Steel beams"});
        numeric(structure,"pierClearance","Pier clearance",1);
    }
    junction(s,list,w);
    if (train) return;
    auto& side = section(list,"Beside the Road");
    choice(side,"railing","Bridge edge",rail,options.find("railing") != nullptr,
           {"guard-rail","railing","wall","fence","none"},[&s,span](Value v){ span.change(s,"railing",v); },
           {"Guard rail","Railing","Wall","Fence","None"});
    const roads::StreetStyle style;
    numeric(side,"gutter","Gutter (m)",style.gutter,true);
    numeric(side,"every","Drain spacing (m)",style.every,true);
    auto& wear = section(list,"Wear");
    numeric(wear,"age","Age",style.age,true);
    numeric(wear,"tyre","Wheel tracks (m)",style.tyre,true);
    numeric(wear,"crackEvery","Crack spacing (m)",style.crack_every,true);
}
}  // namespace jage::editor::road_window
