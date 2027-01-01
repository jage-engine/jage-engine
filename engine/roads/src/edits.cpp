#include "detail.hpp"
#include "jage/roads/line.hpp"
#include "jage/roads/survey.hpp"

#include <iterator>
#include <numbers>
#include <unordered_map>

#include "jage/core/detmath.hpp"

namespace jage::roads {
using namespace detail;
namespace {

Value* named(Value& parent, Text key, Text name, Text field = "id") {
    auto* list = parent.find(key);
    if (!list || !array(*list)) return nullptr;
    for (auto& v : list->as_array()) if (str(v,field) == name) return &v;
    return nullptr;
}

struct Item {
    Array* list = nullptr;
    Value* value = nullptr;
    void remove() const { list->erase(list->begin() + (value - list->data())); }
};

Item lookup(Value& root, Text on) {
    const auto dot = on.find('.');
    if (dot != Text::npos) {
        if (auto* way = named(root,"ways",on.substr(0,dot)))
            if (auto* point = named(*way,"points",on.substr(dot+1))) return {&way->find("points")->as_array(),point};
        return {};
    }
    for (Text key : lists) if (key != "edits")
        if (auto* item = named(root,key,on)) return {&root.find(key)->as_array(),item};
    return {};
}

void append_items(Value& root, Value base) {
    for (Text key : lists) if (key != "edits") {
        auto& target = root.find(key)->as_array();
        auto& source = base.find(key)->as_array();
        target.insert(target.end(), std::make_move_iterator(source.begin()), std::make_move_iterator(source.end()));
    }
}

Value combine(std::span<const Document> surveys) {
    Value root = encode({});
    for (const auto& survey : surveys) append_items(root,encode(survey));
    return root;
}

void assign(Value& item, Text field, const Value& value) {
    if (value.is_null() && field != "from" && field != "to") item.erase(field);
    else item.set(field,value);
}

void apply(Value& root, Value& change, Problems& problems) {
    const auto& id = str(change,"on");
    const auto item = lookup(root,id);
    if (!item.value) {
        problems.push_back({id,"on",id + ".on is missing from the survey, so the edit stays inactive.",Level::warning});
        return;
    }
    if (change.find("drop")) { item.remove(); return; }
    auto* set = change.find("set");
    auto* was = change.find("was");
    if (!set || !was) return;
    std::vector<std::string> matches;
    for (const auto& [key,hand] : set->as_object()) {
        const auto now = compact(get(*item.value,key));
        const auto before = compact(get(*was,key));
        const auto mine = compact(hand);
        if (now == mine) {
            problems.push_back({id,key,id + "." + key + " now matches " + mine + " in the survey, so the edit was removed.",Level::info});
            matches.push_back(key);
        } else {
            if (now != before) problems.push_back({id,key,id + "." + key + " changed in the survey from " + before +
                " to " + now + ", keeping " + mine + " by hand.", Level::warning});
            assign(*item.value,key,hand);
        }
    }
    for (const auto& name : matches) { set->erase(name); was->erase(name); }
}

Value merge_needs(const Value& old, const Value& changes) {
    if (!object(changes)) return changes;
    Value needs = object(old) ? old : Value(Object{});
    for (const auto& [key,value] : changes.as_object()) assign(needs,key,value);
    return needs;
}

bool group_edit(Value& root, const Value& op, std::span<const Document> surveys, Problems& problems) {
    const auto& group = str(op,"group");
    const auto& action = str(op,"op");
    const auto& by = get(op,"by");
    const auto& set = get(op,"set");
    const Fields f{op,identifier(group) ? group : "edit",problems};
    if (!identifier(group) || op.find("on")) { f.bad("group","one group id without an item id"); return false; }
    if (action == "move") {
        if (!coordinate(by)) { f.bad("by","two distances in metres"); return false; }
    } else if (action == "set") {
        if (set.as_object().empty() || std::any_of(set.as_object().begin(),set.as_object().end(),
            [](const auto& x) { return !one(x.first,{"needs","shape","turn"}); })) {
            f.bad("set","needs, shape or turn for all feet");
            return false;
        }
    } else { f.bad("op","move or set for a group"); return false; }

    auto& edits = root.find("edits")->as_array();
    // The index owns its keys while the list of edits grows.
    std::unordered_map<std::string,std::size_t> changes;
    for (std::size_t i = 0; i < edits.size(); ++i) changes.emplace(str(edits[i],"on"),i);
    std::size_t count = 0, bytes = 0;
    const auto member = [&](const Value& original, Value* local) {
        const auto& id = str(original,"id");
        const auto it = changes.find(id);
        Value* change = local || it == changes.end() ? nullptr : &edits[it->second];
        if (change && change->find("drop")) return true;
        const auto current = [&](Text key) -> const Value& {
            if (change) if (const auto* x = get(*change,"set").find(key)) return *x;
            return get(original,key);
        };
        if (current("group").as_string() != group) return true;
        const auto& at = current("at");
        if (!coordinate(at)) { f.bad("group","a group of placed feet"); return false; }
        Value values(Object{});
        if (action == "move") {
            const auto& a = at.as_array();
            const auto& b = by.as_array();
            values.set("at",Array{a[0].as_double()+b[0].as_double(),a[1].as_double()+b[1].as_double()});
        } else {
            for (const auto& [key,value] : set.as_object())
                values.set(key,key == "needs" ? merge_needs(current(key),value) : value);
        }
        bytes += compact(values).size();
        if (bytes > max_bytes) { f.bad("group","changes within the network file size limit"); return false; }
        ++count;
        if (!local && !change) {
            edits.emplace_back(Object{{"on",id},{"set",Object{}},{"was",Object{}}});
            change = &edits.back();
        }
        for (const auto& [key,value] : values.as_object()) {
            if (local) assign(*local,key,value);
            else {
                auto* was = change->find("was");
                auto* fields = change->find("set");
                if (!fields || !was) return false;
                if (!was->find(key)) was->set(key,get(original,key));
                fields->set(key,value);
            }
        }
        return true;
    };
    for (auto& foot : root.find("things")->as_array()) if (!member(foot,&foot)) return false;
    for (const auto& survey : surveys) for (const auto& foot : survey.things) if (!member(foot,nullptr)) return false;
    if (count == 0) f.bad("group","a group with at least one placed foot");
    return count != 0;
}

bool survey_edit(Value& root, const Value& op, std::span<const Document> surveys) {
    const auto& action = str(op,"op");
    const auto& on = str(op,"on");
    Value base = combine(surveys);
    const auto item = lookup(base,on);
    auto& edits = root.find("edits")->as_array();
    auto* change = named(root,"edits",on,"on");
    if (action == "take" || action == "keep") {
        if (!change) return false;
        const auto& field = str(op,"field");
        if (action == "take" && field.empty()) { Item{&edits,change}.remove(); return true; }
        auto* set = change->find("set");
        auto* was = change->find("was");
        if (!set || !was || !set->find(field)) return false;
        if (action == "keep") {
            if (!item.value) return false;
            was->set(field,get(*item.value,field));
        } else {
            set->erase(field);
            was->erase(field);
            if (set->as_object().empty()) Item{&edits,change}.remove();
        }
        return true;
    }
    if (!item.value) return false;
    if (!change) {
        edits.emplace_back(Object{{"on",on},{"set",Object{}},{"was",Object{}}});
        change = &edits.back();
    }
    if (action == "remove") { *change = Object{{"on",on},{"drop",true}}; return true; }
    auto* set = change->find("set");
    auto* was = change->find("was");
    if (!set || !was) return false;
    const auto put = [&](Text field, const Value& value) {
        if (!was->find(field)) was->set(field,get(*item.value,field));
        if (field == "needs") {
            const auto& old = set->find(field) ? get(*set,field) : get(*item.value,field);
            set->set(field,merge_needs(old,value));
        } else set->set(field,value);
    };
    if (action == "move") put("at",get(op,"at"));
    else if (action == "set") {
        const auto& fields = get(op,"set").as_object();
        for (const auto& [key,x] : fields) put(key,x);
    } else return false;
    return true;
}

template<class Fn>
void each_reference(Value& root, Text id, Fn fn) {
    for (auto& w : root.find("ways")->as_array()) for (Text key : {"from","to"}) {
        auto* end = w.find(key);
        if (end && str(*end,"on") == id) fn(*end,Text("at"));
    }
    for (auto& t : root.find("things")->as_array()) {
        auto* row = t.find("row");
        if (row && str(*row,"on") == id) fn(*row,Text("from"));
    }
    for (auto& s : root.find("stretches")->as_array()) if (str(s,"on") == id) fn(s,Text("stretch"));
}

void areas(Value& root, Text id, Text target, Text end, Text new_end, bool reverse) {
    for (auto& a : root.find("areas")->as_array()) {
        auto* holds = a.find("holds");
        if (!holds) continue;
        for (auto& h : holds->as_array()) {
            if (h.as_string() == std::string(id) + "." + std::string(end)) h = std::string(target) + "." + std::string(new_end);
            else if (reverse && h.as_string() == std::string(id) + ".from") h = std::string(id) + ".to";
        }
        if (reverse) continue;
        bool uses = false;
        for (const auto& h : holds->as_array()) if (h.as_string() == std::string(target) + "." + std::string(new_end)) uses = true;
        if (!uses) continue;
        if (auto* waits = a.find("waits")) for (auto& wait : waits->as_array()) if (wait.as_string() == id) wait = target;
        if (auto* corners = a.find("corners")) for (auto& pair : corners->as_object()) {
            auto& name = pair.first;
            const auto bar = name.find('|');
            if (name.substr(0,bar) == id) name = std::string(target) + name.substr(bar);
            else if (name.substr(bar+1) == id) name = name.substr(0,bar+1) + std::string(target);
        }
    }
}

void reverse_way(Value& root, Value& w) {
    const auto id = str(w,"id");
    std::swap(*w.find("from"), *w.find("to"));
    if (auto* rail = w.find("rail")) {
        for (const std::string prefix : {"divert","buffer"}) {
            const Value a = get(*rail,prefix+"From"), b = get(*rail,prefix+"To");
            assign(*rail,prefix+"From",b);
            assign(*rail,prefix+"To",a);
        }
    }
    for (Text key : {"from","to"}) {
        auto* end = w.find(key);
        if (!end->find("model") || !end->find("points")) continue;
        auto& row = end->find("points")->as_array();
        std::vector<Value> strips;
        for (const auto& p : row) strips.push_back(get(p,"strip"));
        std::reverse(row.begin(),row.end());
        for (std::size_t i = 0; i < row.size(); ++i)
            assign(row[i],"strip",strips[i+1 == row.size() ? i : row.size()-2-i]);
    }
    auto& points = w.find("points")->as_array();
    std::reverse(points.begin(),points.end());
    for (auto& p : points) {
        const Value l = get(p,"l"), r = get(p,"r");
        assign(p,"l",r);
        assign(p,"r",l);
        if (auto* angle = p.find("dir")) *angle = angle->as_double() + (angle->as_double() >= 0 ? -180 : 180);
    }
    each_reference(root,id,[](Value& ref,Text key) {
        const auto flip = [&](Text name) {
            if (auto p = parse_place(str(ref,name))) { p->offset *= -1; ref.set(name,write_place(*p)); }
        };
        if (key == "stretch") {
            flip("from");
            flip("to");
            std::swap(*ref.find("from"),*ref.find("to"));
            if (auto* edge = ref.find("platform"); edge && str(*edge,"side") != "both")
                edge->set("side",str(*edge,"side") == "left" ? "right" : "left");
            if (auto* kerb = ref.find("kerb"))
                kerb->set("side",str(*kerb,"side") == "left" ? "right" : "left");
            if (auto* strip = ref.find("strip")) {
                const double left = get(*strip,"left").as_double(), right = get(*strip,"right").as_double();
                strip->set("left",-right);
                strip->set("right",-left);
            }
        } else flip(key);
        if (auto* side = ref.find("side")) *side = side->as_string() == "left" ? "right" : "left";
    });
    areas(root,id,id,"to","from",true);
}

bool split(Value& root, Value& w, const Value& op, const Lines& lines) {
    const auto& id = str(w,"id");
    const auto& next = str(op,"id");
    const auto& at = str(op,"at");
    const auto it = lines.find(id);
    if (it == lines.end() || !identifier(next) || lookup(root,next).value) return false;
    const auto& line = it->second;
    const auto cut = line.metres({at,0});
    if (!cut || *cut <= 0 || *cut >= line.length()) return false;
    auto& points = w.find("points")->as_array();
    const auto mid = std::find_if(points.begin(),points.end(),[&](const Value& p) { return str(p,"id") == at; });
    if (mid == points.end()) return false;
    const auto sample = line.at(*cut);
    for (Text key : {"l","r"}) {
        const auto has_width = [key](const Value& p) { return p.find(key) != nullptr; };
        if (!mid->find(key) && std::any_of(points.begin(),points.end(),has_width))
            mid->set(key,key == "l" ? sample.left : sample.right);
    }
    const auto pin = [&](Value& point, double metre) {
        if (point.find("dir")) return;
        const auto dir = line.at(metre).direction;
        point.set("dir",core::detmath::atan2(dir.x,dir.z) * (180 / std::numbers::pi));
    };
    pin(*mid,*cut);
    // A two-point half also loses the reflected tangent at its outer end.
    if (mid == points.begin()+1 && line.metres({str(points.front(),"id"),0}) == 0)
        pin(points.front(),0);
    if (points.end()-mid == 2 && line.metres({str(points.back(),"id"),0}) == line.length())
        pin(points.back(),line.length());
    Value tail = w;
    tail.set("points",Array(mid,points.end()));
    points.erase(mid+1,points.end());
    if (auto* rail = w.find("rail")) {
        for (Text field : {"bufferTo","divertTo"}) rail->erase(field);
        for (Text field : {"bufferFrom","divertFrom","train"}) tail.find("rail")->erase(field);
    }
    tail.set("id",next);
    tail.set("from",Object{{"on",id},{"at",at}});
    w.set("to",nullptr);
    Array added;
    each_reference(root,id,[&](Value& ref, Text key) {
        const auto locate = [&](Text field) {
            const auto place = parse_place(str(ref,field));
            return place ? line.metres(*place).value_or(0) : 0;
        };
        const auto rebase = [&](Value& value,Text field, bool right) {
            const auto place = parse_place(str(value,field));
            if (!place) return;
            const double anchor = line.metres({place->point,0}).value_or(*cut);
            if ((right && anchor < *cut) || (!right && anchor > *cut))
                value.set(field,write_place({at,anchor + place->offset - *cut}));
        };
        if (key == "stretch") {
            const bool a = locate("from") >= *cut, b = locate("to") > *cut;
            if (a != b) {
                Value other = ref;
                other.set("id",str(ref,"id") + "X" + next);
                other.set("on",next);
                const Text first = a ? "to" : "from", last = a ? "from" : "to";
                other.set(first,at);
                ref.set(last,at);
                rebase(ref,first,false);
                rebase(other,last,true);
                added.push_back(std::move(other));
            } else {
                if (a) ref.set("on",next);
                rebase(ref,"from",a);
                rebase(ref,"to",a);
            }
        } else {
            const bool right = locate(key) > *cut;
            if (right) ref.set("on",next);
            rebase(ref,key,right);
        }
    });
    for (auto& v : added) root.find("stretches")->as_array().push_back(std::move(v));
    areas(root,id,next,"to","to",false);
    root.find("ways")->as_array().push_back(std::move(tail));
    return true;
}

bool join(Value& root, Value& w, const Value& op) {
    const auto id = str(w,"id");
    const auto& next = str(op,"with");
    auto* other = named(root,"ways",next);
    if (!other || other == &w || str(w,"kind") != str(*other,"kind")) return false;
    auto& points = w.find("points")->as_array();
    const auto& tail = get(*other,"points").as_array();
    if (points.empty() || tail.empty() || compact(get(points.back(),"at")) != compact(get(tail.front(),"at"))) return false;
    if (other->find("rail") || w.find("rail")) {
        Value head = get(w,"rail"), end = get(*other,"rail");
        if (head.is_null()) head = Object{};
        if (end.is_null()) end = Object{};
        for (Text field : {"bufferTo","divertTo"}) {
            assign(head,field,get(end,field));
            end.erase(field);
        }
        Value shared = head;
        for (Text field : {"bufferFrom","divertFrom","train"}) shared.erase(field);
        for (Text field : {"bufferTo","divertTo"}) shared.erase(field);
        if (compact(shared) != compact(end)) return false;
        w.set("rail",std::move(head));
    }
    const auto before = str(tail.front(),"id"), after = str(points.back(),"id");
    points.insert(points.end(),tail.begin()+1,tail.end());
    w.set("to",get(*other,"to"));
    each_reference(root,next,[&](Value& ref,Text key) {
        ref.set("on",id);
        for (Text field : {"from","to","at"}) if (key == field || key == "stretch") {
            if (auto p = parse_place(str(ref,field)); p && p->point == before) ref.set(field,write_place({after,p->offset}));
        }
    });
    areas(root,next,id,"to","to",false);
    Item{&root.find("ways")->as_array(),other}.remove();
    return true;
}
}  // namespace

Document reconcile(Document& hand, std::span<const Document> surveys, Problems& problems, Kinds kinds) {
    Value imported = combine(surveys);
    for (auto& change : hand.edits) apply(imported,change,problems);
    Value root = encode(hand);
    root.set("base", Array{});
    root.set("edits", Array{});
    append_items(root,std::move(imported));
    std::erase_if(hand.edits,[](const Value& v) { return v.find("set") && get(v,"set").as_object().empty(); });
    Document merged;
    decode(root,merged,problems,kinds);
    return merged;
}

bool edit(Document& document, const Value& op, Problems& problems, Kinds kinds, std::span<const Document> surveys) {
    const auto start = problems.size();
    const auto& action = str(op,"op");
    const auto& on = str(op,"on");
    const auto refuse = [&] {
        Fields{op,on.empty() ? "edit" : on,problems}.bad("op","an applicable operation and valid target");
        return false;
    };
    Value root = encode(document);
    const auto item = lookup(root,on);
    if (action == "batch") {
        const auto& steps = get(op,"steps").as_array();
        if (steps.empty() || steps.size() > 16) return refuse();
        Document result = document;
        for (const auto& step : steps) {
            if (str(step,"op") == "batch") return refuse();
            if (!edit(result,step,problems,kinds,surveys)) return false;
        }
        document = std::move(result);
        return true;
    }
    if (action == "done") {
        const auto& id = str(op,"id");
        const auto& pair_id = str(op,"pair");
        const auto& pairs = get(op,"pairs").as_array();
        if (int(!id.empty()) + int(!pair_id.empty()) + int(!pairs.empty()) != 1 ||
            std::any_of(pairs.begin(),pairs.end(),[](const Value& v){ return v.as_string().empty(); })) {
            Fields{op,on,problems}.bad("done","a check id, a corner pair or the list of filled pairs");
            return false;
        }
        for (const auto& survey : surveys) {
            for (const auto& row : survey_review(survey,document)) {
                if (str(row,"on") != on || str(row,"id") != id || str(row,"pair") != pair_id) continue;
                const auto& filled = get(row,"pairs").as_array();
                if (!std::equal(filled.begin(),filled.end(),pairs.begin(),pairs.end(),
                                [](const Value& a, const Value& b){ return a.as_string() == b.as_string(); })) continue;
                Array places;
                if (const auto* change = named(root,"edits",on,"on"))
                    places = get(get(*change,"set"),"corrected").as_array();
                if (!filled.empty()) places.insert(places.end(),filled.begin(),filled.end());
                else places.emplace_back(id.empty() ? pair_id : id);
                const Value set = Object{{"op","set"},{"on",on},{"set",Object{{"corrected",std::move(places)}}}};
                return edit(document,set,problems,kinds,surveys);
            }
        }
        return refuse();
    } else if (action == "move-junction" || action == "take-junction") {
        Document source = document;
        if (!surveys.empty()) source = reconcile(source,surveys,problems,kinds);
        auto node = std::find_if(source.nodes.begin(),source.nodes.end(),[&](const Value& n){ return str(n,"id") == on; });
        if (node == source.nodes.end()) return refuse();
        const auto& at = get(*node,"at").as_array();
        const bool take = action == "take-junction";
        const auto change = [&](const std::string& id) {
            if (auto* local = lookup(root,id).value) {
                if (take) return false;
                local->set("at",get(op,"at"));
                return true;
            }
            return survey_edit(root,Object{{"op",take ? "take" : "move"},{"on",id},{"at",get(op,"at")},{"field","at"}},surveys);
        };
        if (at.size() != 2 || !change(on)) return refuse();
        Value original;
        if (take) {
            auto base = combine(surveys);
            if (const auto* n = named(base,"nodes",on)) original = get(*n,"at");
        }
        for (const auto& way : source.ways) for (bool start_end : {true,false}) {
            if ((start_end ? way.from : way.to).as_string() != on || way.points.empty()) continue;
            const auto& tip = start_end ? way.points.front() : way.points.back();
            if (tip.at.x == at[0].as_double() && tip.at.z == at[1].as_double()) {
                const auto id = way.id + "." + tip.id;
                if (take) {
                    if (auto* local = lookup(root,id).value) {
                        if (original.is_null()) return refuse();
                        local->set("at",original);
                        continue;
                    }
                    if (!named(root,"edits",id,"on")) continue;
                }
                if (!change(id)) return refuse();
            }
        }
    } else if (op.find("group")) {
        if (!group_edit(root,op,surveys,problems)) return false;
    } else if (action == "add") {
        const auto& key = str(op,"list");
        if (key == "points") {
            auto* w = named(root,"ways",on);
            if (!w) return refuse();
            auto& list = w->find("points")->as_array();
            auto pos = list.end();
            if (op.find("before")) {
                pos = std::find_if(list.begin(),list.end(),[&](const Value& p) { return str(p,"id") == str(op,"before"); });
                if (pos == list.end()) return refuse();
            }
            list.insert(pos,get(op,"value"));
        } else if (one(key,{"ways","nodes","stretches","things","crossings","fields","areas"}))
            root.find(key)->as_array().push_back(get(op,"value"));
        else return refuse();
    } else if (!item.value || action == "take" || action == "keep") {
        if (!survey_edit(root,op,surveys)) return refuse();
    } else if (action == "remove") item.remove();
    else if (action == "move" && item.value->find("at")) item.value->set("at",get(op,"at"));
    else if (action == "set" && !get(op,"set").as_object().empty() && !get(op,"set").find("id")) {
        const auto& fields = get(op,"set").as_object();
        for (const auto& [key,x] : fields)
            assign(*item.value,key,key == "needs" ? merge_needs(get(*item.value,key),x) : x);
    } else if (named(root,"ways",on) == item.value) {
        if (action == "reverse") reverse_way(root,*item.value);
        else if (action == "split") {
            Document source = document;
            if (!surveys.empty()) source = reconcile(source,surveys,problems,kinds);
            // Only horizontal distances enter the remapping.
            for (auto& w : source.ways) for (auto& p : w.points) { p.y = 0; p.lift.reset(); }
            for (auto& n : source.nodes) { n.set("y",0); n.erase("lift"); }
            const auto lines = build_lines(source,kinds,{},problems);
            if (!split(root,*item.value,op,lines)) return refuse();
        } else if (action != "join" || !join(root,*item.value,op)) return refuse();
    } else return refuse();
    Document candidate;
    if (!decode(root,candidate,problems,kinds)) return false;
    if (!surveys.empty()) reconcile(candidate,surveys,problems,kinds);
    if (failed(problems,start)) return false;
    document = std::move(candidate);
    return true;
}
}  // namespace jage::roads
