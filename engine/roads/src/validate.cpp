#include "detail.hpp"

#include <unordered_set>

namespace jage::roads::detail {
namespace {

bool reference_name(Text name) {
    return !name.empty() && name.size() <= 256 && name.find_first_not_of(' ') != Text::npos &&
           std::none_of(name.begin(),name.end(),[](char c) { return static_cast<unsigned char>(c) < 32; });
}

void model_end(const Fields& f) {
    const auto& v = f.v;
    f.unknown({"model","edge","points","run","on","at","side","join","taper"});
    f.expect("model",reference_name(str(v,"model")),"a model object name");
    f.expect("edge",reference_name(str(v,"edge")),"a named model edge");
    for (Text key : {"on","at","side","join","taper"}) if (v.find(key)) f.bad(key,"no way attachment on a model end");
    f.range("run",0.5,200);
    if (!v.find("points")) return;
    const auto& row = get(v,"points").as_array();
    if (row.size() < 2 || row.size() > 1000) {
        f.bad("points","2 to 1000 edge points in order from left to right");
        return;
    }
    for (std::size_t i = 0; i < row.size(); ++i) {
        const auto& p = row[i];
        const Fields e{p,f.id,f.problems,f.prefix + "points[" + std::to_string(i) + "]."};
        e.unknown({"at","height","strip"});
        e.expect("at",coordinate(get(p,"at")),"two coordinates in metres");
        e.range("height",-100000,100000,true);
        e.choice("strip",{"road","passage","lane","parking","cycle","kerb top","kerb face","pavement","island","wall"});
    }
}

bool crossing_line(const Array& line) {
    if (line.size() < 2 || line.size() > 1000) return false;
    XZ previous;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (!coordinate(line[i])) return false;
        const auto& pair = line[i].as_array();
        const XZ here{pair[0].as_double(),pair[1].as_double()};
        const double x = here.x - previous.x, z = here.z - previous.z;
        if (i && x*x + z*z < 0.01 - 1e-12) return false;
        previous = here;
    }
    return true;
}

void crossing(const Fields& f) {
    f.unknown({"id","line","width","kerb","run","cut"});
    f.expect("line",crossing_line(get(f.v,"line").as_array()),"2 to 1000 positions at least 0.1 m apart");
    f.range("width",0.5,50);
    f.range("kerb",0,0.3);
    f.range("run",0.05,20);
    if (f.v.find("cut")) f.expect("cut",get(f.v,"cut").type() == Type::Bool,"true or false");
}

void arm_strip(const Fields& f, const Value& v) {
    if (!object(v)) { f.bad("strip","a strip with right and left offsets"); return; }
    const Fields s{v,f.id,f.problems,"strip."};
    s.unknown({"strip","right","left"});
    s.choice("strip",{"lane","parking","cycle","bus"},true);
    s.range("right",-1e8,1e8,true);
    s.range("left",-1e8,1e8,true);
    if (number(get(v,"right")) && number(get(v,"left")) && get(v,"left").as_double() <= get(v,"right").as_double())
        s.bad("left","an offset greater than right");
}

bool outline(const Array& line) {
    if (line.size() < 3 || line.size() > 2000) return false;
    double area = 0;
    XZ first, previous;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (!coordinate(line[i])) return false;
        const auto& pair = line[i].as_array();
        const XZ here{pair[0].as_double(),pair[1].as_double()};
        if (std::abs(here.x) > 200 || std::abs(here.z) > 200) return false;
        if (i == 0) first = here;
        else area += previous.x * here.z - previous.z * here.x;
        previous = here;
    }
    return std::abs(area + previous.x * first.z - previous.z * first.x) > 1e-10;
}

void end(const Fields& f, Text key) {
    const auto& v = get(f.v, key);
    if (!f.v.find(key) || (!v.is_null() && !object(v) && !identifier(v.as_string()))) {
        f.bad(key, "null, a node id or an attachment");
        return;
    }
    if (!object(v)) return;
    const Fields a{v, f.id, f.problems, std::string(key) + "."};
    if (v.find("model") || v.find("edge")) {
        model_end(a);
        return;
    }
    a.unknown({"on","at","side","join","taper"});
    a.expect("on", identifier(str(v,"on")), "a way id");
    a.expect("at", parse_place(str(v,"at")).has_value(), "a point and signed metres");
    a.choice("side", {"left","right"});
    a.choice("join", {"mouth","merge"});
    a.range("taper", 0.001, 1e5, str(v,"join") == "merge");
}

void position(const Fields& f) {
    const auto& v = f.v;
    f.expect("at", coordinate(get(v,"at")), "two coordinates in metres");
    f.range("y", -1e6, 1e6);
    if (v.find("y") && v.find("lift")) f.bad("lift", "only one of y and lift");
    else f.range("lift", -1e6, 1e6);
}

void survey_fields(const Fields& f, Names known, Names kept, Object& extra) {
    for (const auto& member : f.v.as_object()) {
        if (one(member.first,known)) continue;
        if (!one(member.first,kept)) f.bad(member.first,"a known field (unknown value kept)",Level::warning);
        extra.push_back(member);
    }
}

void way(const Fields& f, Document& out, Kinds kinds, std::unordered_set<Text>& ids) {
    const auto before = f.problems.size();
    const auto& v = f.v;
    Way w;
    survey_fields(f,{"id","name","kind","from","to","points","barrier","rail"},
                  {"source","record","layer","oneway","lanes","kerbs","checks","disagreements","corrected"},w.extra);
    if (v.find("kerbs") && !array(get(v,"kerbs"))) f.bad("kerbs","a list");
    const auto& kerbs = get(v,"kerbs").as_array();
    for (const auto& edge : kerbs) {
        const auto before_edge = f.problems.size();
        f.expect("kerbs",one(str(edge,"side"),{"left","right"}) && one(str(edge,"state"),{"filled","measured"}) &&
                 number(get(edge,"from"),0,1e9) && number(get(edge,"to"),0,1e9) &&
                 get(edge,"from").as_double() < get(edge,"to").as_double() && !str(edge,"source").empty() &&
                 number(get(edge,"year"),1,9999),"a side, interval, source, year and state");
        if (f.problems.size() != before_edge) break;
    }
    rail_field(f,w.extra,false);
    barrier_field(f,&w.extra);
    w.id = f.id;
    w.kind = str(v, "kind");
    w.name = str(v, "name");
    f.expect("kind", find_kind(w.kind, kinds) != nullptr, "a known way kind");
    if (v.find("name")) f.expect("name", string(get(v,"name")) && w.name.size() <= 512, "text up to 512 bytes");
    end(f, "from");
    end(f, "to");
    w.from = get(v,"from");
    w.to = get(v,"to");
    const auto& points = get(v,"points");
    const auto& list = points.as_array();
    const auto adds = [](const Value& e) { return e.is_null() || e.find("model") ? std::size_t{0} : std::size_t{1}; };
    const auto ends = adds(w.from) + adds(w.to);
    f.expect("points", array(points) && list.size() + ends >= 2 && list.size() <= 65536, "at least two positions including joined ends");
    w.points.reserve(list.size());
    std::unordered_set<Text> local;
    for (const auto& row : list) {
        const auto& id = str(row,"id");
        const Fields p{row, identifier(id) ? id : w.id + ".points[" + std::to_string(w.points.size()) + "]", f.problems};
        if (!object(row)) { p.bad("point", "a point object"); continue; }
        p.expect("id", identifier(id) && local.emplace(id).second, "a unique point id");
        Point point;
        point.id = id;
        p.unknown({"id","at","y","lift","dir","l","r"}, &point.extra);
        position(p);
        if (const auto& at = get(row,"at").as_array(); at.size() == 2) {
            point.at = {at[0].as_double(), at[1].as_double()};
            if (!w.points.empty() && std::abs(w.points.back().at.x-point.at.x) < 0.002 &&
                std::abs(w.points.back().at.z-point.at.z) < 0.002 && coordinate(get(row,"at")) &&
                decimal(w.points.back().at.x) == decimal(point.at.x) &&
                decimal(w.points.back().at.z) == decimal(point.at.z))
                p.bad("at", "a position different from the preceding point");
        }
        p.range("dir", -360, 360);
        p.range("l", 0.001, 10000);
        p.range("r", 0.001, 10000);
        auto take = [&](Text name, std::optional<double>& field) { if (const auto* x = row.find(name)) field = x->as_double(); };
        take("y", point.y);
        take("lift", point.lift);
        take("dir", point.dir);
        take("l", point.l);
        take("r", point.r);
        w.points.push_back(std::move(point));
    }
    if (!failed(f.problems, before) && ids.emplace(str(v,"id")).second) out.ways.push_back(std::move(w));
}

void thing(const Fields& f) {
    const auto& v = f.v;
    f.unknown({"id","row","at","tag","part","turn","shape","needs","group","building","offset","lift","omit"});
    if (v.find("offset")) f.expect("offset",v.find("part") && coordinate(get(v,"offset")),"left and forward metres on a row part");
    if (v.find("omit")) f.expect("omit",v.find("part") && get(v,"omit").type() == Type::Bool,"true or false on a row part");
    f.range("lift",-10000,10000);
    if (v.find("building")) f.expect("building",get(v,"building").type() == Type::Bool,"true or false");
    if (v.find("group")) f.expect("group",identifier(str(v,"group")) && v.find("at"),"a group id on a placed thing");
    int locations = 0;
    for (Text key : {"row","at","tag","part"}) if (v.find(key)) ++locations;
    if (locations != 1) f.bad("location", "one of row, at, tag or part");
    if (v.find("at")) f.expect("at", coordinate(get(v,"at")), "two coordinates in metres");
    if (v.find("tag")) f.expect("tag", !str(v,"tag").empty() && str(v,"tag").size() <= 64, "a tag up to 64 bytes");
    if (v.find("part")) {
        const Text part = str(v,"part");
        const auto slash = part.find('/');
        f.expect("part", slash != Text::npos && identifier(part.substr(0,slash)) && slash + 1 < part.size() &&
                 part.find_first_not_of("0123456789", slash + 1) == Text::npos, "a row id and /number");
    }
    f.range("turn", -360, 360);
    if (const auto* row = v.find("row")) {
        const Fields r{*row, f.id, f.problems, "row."};
        r.unknown({"on","from","every","pair"});
        r.expect("on", identifier(str(*row,"on")), "a way id");
        r.expect("from", parse_place(str(*row,"from")).has_value(), "a point and signed metres");
        r.range("every", 0.001, 1e6, true);
        r.range("pair", 0.001, 1e5);
    }
    const auto& shape = get(v,"shape");
    if (v.find("shape") || v.find("row") || v.find("at")) {
        int forms = 0;
        for (Text key : {"round","box","line"}) if (shape.find(key)) ++forms;
        if (forms != 1) f.bad("shape", "one round radius, box size or closed line");
        else {
            const Fields s{shape, f.id, f.problems, "shape."};
            s.unknown({"round","box","line"});
            s.range("round",0.001,100);
            if (const auto* line = shape.find("line"))
                s.expect("line",outline(line->as_array()),"3 to 2000 local points enclosing an area within 200 m on each axis");
            if (const auto* box = shape.find("box"))
                s.expect("box", coordinate(*box) && number(box->as_array()[0],0.001,200) && number(box->as_array()[1],0.001,200),
                         "two dimensions from 0.001 to 200 m");
        }
    }
    if (const auto* needs = v.find("needs")) {
        f.expect("needs", object(*needs), "an object");
        const Fields n{*needs, f.id, f.problems, "needs."};
        n.unknown({"clear","answer","lane"});
        n.range("clear",0,20);
        n.range("lane",0,50);
        n.choice("answer", {"round","island","split","narrow","step-back","stand","auto"});
    }
}

void item(Text key, const Fields& f, Kinds kinds) {
    const auto& v = f.v;
    if (key == "nodes") {
        f.unknown({"id","at","y","lift","as","set"});
        position(f);
        f.choice("as", {"junction","roundabout"});
    } else if (key == "stretches") {
        f.unknown({"id","on","from","to","as","set","kerb","strip","platform"});
        f.expect("on", identifier(str(v,"on")), "a way id");
        for (Text k : {"from","to"}) f.expect(k, parse_place(str(v,k)).has_value(), "a point and signed metres");
        f.choice("as", {"ground","bridge","tunnel","wall"});
        if (const auto* platform = v.find("platform")) {
            const Fields edge{*platform,f.id,f.problems,"platform."};
            edge.unknown({"side","height","distance"});
            edge.choice("side",{"left","right","both"},true);
            edge.range("height",0,3);
            edge.range("distance",0.5,20);
        }
        if (const auto* kerb = v.find("kerb")) {
            if (!object(*kerb)) f.bad("kerb","a side, height and optional run");
            else {
                const Fields k{*kerb,f.id,f.problems,"kerb."};
                k.unknown({"side","height","run"});
                k.choice("side",{"left","right"},true);
                k.range("height",0,0.3);
                k.range("run",0.05,100);
            }
        }
        if (const auto* strip = v.find("strip")) arm_strip(f,*strip);
        if (v.find("kerb") || v.find("strip")) {
            const auto from = parse_place(str(v,"from")), to = parse_place(str(v,"to"));
            if (from && to && from->point == to->point &&
                (from->offset > to->offset || (v.find("strip") && from->offset == to->offset)))
                f.bad("to",v.find("strip") ? "a place after from" : "a place at or after from");
        }
    } else if (key == "crossings") crossing(f);
    else if (key == "things") thing(f);
    else if (key == "fields") {
        f.unknown({"id","does","kind","line","round","barrier"});
        barrier_field(f);
        f.choice("does", {"road","island","pavement","green","water","parking","deck","lane","cycle"}, true);
        const auto& points = get(v,"line").as_array();
        f.expect("line", points.size() >= 3 && std::all_of(points.begin(), points.end(), coordinate), "at least three coordinate pairs");
        f.range("round", 0, 1e5);
        if (v.find("kind")) f.expect("kind", find_kind(str(v,"kind"), kinds) != nullptr, "a known way kind");
    } else if (key == "areas") {
        f.unknown({"id","holds","corners","waits","surveyCorners","node","checks","corrected"});
        const auto& holds = get(v,"holds").as_array();
        f.expect("holds", !holds.empty() && std::all_of(holds.begin(), holds.end(), [](const Value& x) {
            const Text ref = x.as_string();
            return (ref.ends_with(".from") || ref.ends_with(".to")) && identifier(ref.substr(0,ref.find('.')));
        }), "way ends");
        if (const auto* corners = v.find("corners")) {
            f.expect("corners", object(*corners), "a map of radii");
            for (const auto& [pair, r] : corners->as_object()) {
                const auto sep = pair.find('|');
                if (sep == std::string::npos || !identifier(Text(pair).substr(0,sep)) || !identifier(Text(pair).substr(sep+1)) || !number(r,0,1e5))
                    Fields{*corners, f.id, f.problems, "corners."}.bad(pair,"two way ids and a nonnegative radius");
            }
        }
        if (const auto* waits = v.find("waits"))
            f.expect("waits", array(*waits) && std::all_of(waits->as_array().begin(), waits->as_array().end(),
                     [](const Value& x) { return identifier(x.as_string()); }), "way ids");
    } else if (key == "edits") {
        f.unknown({"on","set","was","drop"});
        const Text on = str(v,"on");
        const auto dot = on.find('.');
        f.expect("on", identifier(on.substr(0,dot)) && (dot == Text::npos || identifier(on.substr(dot + 1))), "an item or way.point id");
        if (v.find("drop")) f.expect("drop", get(v,"drop").type() == Type::Bool && get(v,"drop").as_bool() && !v.find("set"), "true without set");
        else {
            const auto& set = get(v,"set");
            const auto& was = get(v,"was");
            f.expect("set", !set.as_object().empty() && !set.find("id"), "fields to change");
            f.expect("was", object(was) && std::all_of(set.as_object().begin(), set.as_object().end(),
                     [&](const auto& pair) { return was.find(pair.first); }), "the previous value of each field");
        }
    }
    if (key == "nodes" || key == "stretches") {
        if (const auto* set = v.find("set")) {
            f.expect("set", object(*set), "an object");
            overrides(*set, f.id, f.problems);
        }
    }
}

bool base_path(Text s) {
    if (!s.starts_with("roads/") || !s.ends_with(".network.json") || s.size() > 256 || s.find("..") != Text::npos) return false;
    return s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-/") == Text::npos;
}
}  // namespace

bool decode(const Value& root, Document& out, Problems& problems, Kinds kinds) {
    const auto start = problems.size();
    out = {};
    const Fields file{root, "file", problems};
    file.unknown({"format","version","base","nodes","ways","stretches","things","crossings","fields","areas","edits"}, &out.extra);
    if (const auto* base = root.find("base")) {
        const auto& paths = base->as_array();
        if (!array(*base) || paths.size() > 64) file.bad("base", "a list of at most 64 files");
        else for (const auto& path : paths) {
            const auto& s = path.as_string();
            if (!base_path(s) || std::find(out.base.begin(), out.base.end(), s) != out.base.end()) file.bad("base", "distinct roads/*.network.json paths");
            else out.base.push_back(s);
        }
    }
    std::unordered_set<Text> ids, edits;
    Array* targets[] = {&out.nodes, nullptr, &out.stretches, &out.things, &out.crossings, &out.fields, &out.areas, &out.edits};
    static_assert(std::size(targets) == std::size(lists));
    out.ways.reserve(get(root,"ways").as_array().size());
    for (std::size_t i = 0; i < std::size(lists); ++i) {
        const Text key = lists[i];
        const auto* list = root.find(key);
        if (!list) continue;
        if (!array(*list) || list->as_array().size() > 65536) { file.bad(key, "a list of at most 65536 items"); continue; }
        std::size_t index = 0;
        for (const auto& v : list->as_array()) {
            const auto before = problems.size();
            const auto& id = str(v,key == "edits" ? "on" : "id");
            const std::string label = std::string(key) + "[" + std::to_string(index++) + "]";
            const Fields f{v, id.empty() || id.size() > 129 ? label : id, problems};
            if (!object(v)) { f.bad("item", "an object"); continue; }
            if (key == "edits") {
                if (!edits.insert(id).second) f.bad("on","one edit per item");
            } else if (!identifier(id) || ids.contains(id)) f.bad("id","a unique item id");
            if (key == "ways") {
                if (before == problems.size()) way(f,out,kinds,ids);
                continue;
            }
            item(key,f,kinds);
            if (!failed(problems, before)) {
                if (key != "edits") ids.emplace(id);
                targets[i]->push_back(v);
            }
        }
    }
    references(out, problems);
    return !failed(problems, start);
}
}  // namespace jage::roads::detail
