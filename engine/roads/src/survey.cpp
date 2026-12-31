#include "survey_data.hpp"
#include "jage/roads/survey.hpp"

#include <charconv>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::roads::survey {
std::string stable(Text source, Text id, std::uint32_t part) {
    std::uint64_t number_id = 0;
    const auto r = std::from_chars(id.data(),id.data()+id.size(),number_id);
    if (r.ec == std::errc{} && r.ptr == id.data()+id.size()) return survey_id('k',source,number_id,part);
    return survey_id('k',std::string(source)+"/text",core::xxh64(id.data(),id.size()),part);
}

namespace {
bool option(const Feature& row, Text name, double& value, double lo, double hi) {
    return row.attr(name).is_null() || numeric(row.attr(name),value,lo,hi);
}

bool flag(const Value& v, bool& value) {
    if (v.is_null()) return true;
    if (v.type() == Type::Bool) { value = v.as_bool(); return true; }
    const auto text = label(v);
    if (!one(text,{"true","false","yes","no","0","1"})) return false;
    value = one(text,{"true","yes","1"});
    return true;
}

bool centre(Network& net, const Feature& row, Kinds& kinds, const LoadKind& load_kind) {
    const auto id = key(row);
    auto [it,inserted] = net.roads.try_emplace(id);
    if (!inserted) return net.fail(id,"repeats a source way");
    auto& road = it->second;
    road.feature = &row;
    auto& way = road.way;
    way.id = stable(row.source->name,row.id());
    way.name = row.attr("name").as_string();
    way.kind = row.attr("kind").as_string();
    if (way.kind.empty()) way.kind = "town-street";
    if (load_kind && !load_kind(way.kind,kinds)) return false;
    const auto* kind = find_kind(way.kind,kinds);
    if (!kind || way.name.size() > 512) return net.fail(id,"needs a known kind and a name of at most 512 bytes");
    double width = 0;
    for (const auto& strip : kind->strips) if (one(strip.type,{"lane","track"})) width += strip.width;
    if (width == 0) for (const auto& strip : kind->strips) width += strip.width;
    int lanes = 0;
    bool bridge = false, tunnel = false, oneway = false;
    if (!option(row,"width",width,0.002,20000) || (!row.attr("lanes").is_null() && !integer(row.attr("lanes"),lanes,1,64)) ||
        (!row.attr("layer").is_null() && !integer(row.attr("layer"),road.layer,-100,100)) ||
        !flag(row.attr("bridge"),bridge) || !flag(row.attr("tunnel"),tunnel) || !flag(row.attr("oneway"),oneway) ||
        (bridge && tunnel)) return net.fail(id,"needs valid width, lanes, one way, bridge, tunnel and layer");
    road.half = mm(width/2);
    if (!road.layer) road.layer = bridge ? 1 : tunnel ? -1 : 0;
    if (bridge || (!tunnel && road.layer > 0)) road.structure = "bridge";
    if (tunnel || (!bridge && road.layer < 0)) road.structure = "tunnel";
    way.extra = {{"source",row.source->name},{"record",row.id()},{"layer",road.layer},{"oneway",oneway}};
    if (lanes) way.extra.emplace_back("lanes",lanes);
    if (!fit(row.path,way,net.data)) return net.fail(id,"cannot fit this line within the work and tolerance limits");
    road.line = Line::build(way,*kind,[](XZ){ return 0.; },net.problems);
    return road.line.length() > 0;
}

bool thing(Network& net, const Feature& f) {
    double turn = 0, clear = 0.25, lane = 2.75, radius = 0, across = 0, along = 0;
    if (!option(f,"turn",turn,-360,360) || !option(f,"clear",clear,0,20) || !option(f,"lane",lane,0.001,50))
        return net.fail(key(f),"needs a valid turn, clearance and lane");
    auto shape = f.attr("shape").as_string();
    auto group = label(f.attr("group"));
    if (!group.empty() && !identifier(group)) group = stable(f.source->name+"/group",group);
    XZ at = f.path.front();
    Value geometry(Object{});
    if (f.path.size() > 1 || shape == "line") {
        Array line;
        if (f.path.size() > 1) {
            if (f.path.size() > 2001 || length(f.path.front()-f.path.back()) != 0) return net.fail(key(f),"needs a closed outline");
            at = {};
            for (std::size_t i = 1; i < f.path.size(); ++i) at = at+f.path[i];
            at = snap(at*(1/static_cast<double>(f.path.size()-1)));
            const XZ dir = direction(turn);
            for (std::size_t i = 1; i < f.path.size(); ++i) {
                const auto p = f.path[i]-at;
                line.push_back(pair({-dot(left(dir),p),dot(dir,p)}));
            }
        } else {
            const auto& points = f.attr("line").as_array();
            if (points.size() > 2000 || !net.data.spend(points.size()*16)) return net.fail(key(f),"exceeds the outline limit");
            for (const auto& p : points) {
                if (!coordinate(p)) return net.fail(key(f),"needs pairs of local coordinates");
                line.push_back(pair(xz(p)));
            }
        }
        geometry.set("line",std::move(line));
    } else if (one(shape,{"circle","round"})) {
        if (!numeric(f.attr("radius"),radius,0.001,100)) return net.fail(key(f),"needs a radius");
        geometry.set("round",mm(radius));
    } else {
        if (!one(shape,{"box","block","plinth"}) || !numeric(f.attr("across"),across,0.001,200) ||
            !numeric(f.attr("along"),along,0.001,200)) return net.fail(key(f),"needs an outline or box dimensions");
        if (shape == "plinth") {
            Array line;
            const double a = across/2, b = along/2, c = std::min(a,b)*0.25;
            for (const auto p : {XZ{-a+c,-b},XZ{a-c,-b},XZ{a,-b+c},XZ{a,b-c},XZ{a-c,b},XZ{-a+c,b},XZ{-a,b-c},XZ{-a,-b+c}})
                line.push_back(pair(p));
            geometry.set("line",std::move(line));
        } else geometry.set("box",Array{mm(across),mm(along)});
    }
    const auto& answer = f.attr("answer").as_string();
    if (answer.size() > 32) return net.fail(key(f),"needs a road answer");
    Value item(Object{{"id",stable(f.source->name,f.id(),1)},{"at",pair(at)},{"turn",mm(turn)},{"shape",std::move(geometry)},
        {"needs",Object{{"answer",answer.empty() ? "auto" : answer},{"lane",mm(lane)},{"clear",mm(clear)}}}});
    if (!group.empty()) item.set("group",group);
    net.base.things.push_back(std::move(item));
    return true;
}

bool load(Network& net, const SurveyInput& input, Value& report, Kinds& kinds, const LoadKind& load_kind) {
    auto& data = net.data;
    const auto& table = input.table;
    Array credits;
    if (!survey_credits(table,credits,net.problems)) return false;
    report.set("credits",std::move(credits));
    if ((table.find("tolerance") && !numeric(get(table,"tolerance"),data.tolerance,0.005,5)) ||
        (table.find("join") && !numeric(get(table,"join"),data.join,0,100)))
        return net.fail("table","needs a tolerance of 0.005 to 5 m and a join distance of 0 to 100 m");
    XZ lo{}, hi{};
    double limit = 0;
    const auto& world = input.world;
    if (table.find("world") || !world.is_null()) {
        const auto& frame = get(get(world,"terrain"),"survey");
        const auto& grid = get(world,"grid");
        double cell = 0;
        if (!coordinate(get(frame,"origin")) || !integer(get(frame,"crs"),data.frame.crs,1,1000000) ||
            data.frame.crs == 4326 || !numeric(get(frame,"scale"),data.frame.scale,1e-6,1e6) ||
            !coordinate(get(grid,"origin")) || !coordinate(get(grid,"count")) ||
            !numeric(get(grid,"cell"),cell,0.001,1e7) || !numeric(get(table,"maxDistance"),limit,0,1e6))
            return net.fail("world","needs a projected terrain survey, grid and maxDistance in metres");
        data.frame.origin = xz(get(frame,"origin"));
        lo = xz(get(grid,"origin"));
        hi = lo+xz(get(grid,"count"))*cell;
        if (hi.x <= lo.x || hi.z <= lo.z) return net.fail("world","needs a nonempty grid");
    }
    const auto& rows = get(table,"sources").as_array();
    if (input.files.size() > 64) return net.fail("lines","exceeds the source limit");
    data.sources.reserve(rows.size());
    std::set<std::string> paths;
    std::size_t total = 0;
    for (const auto& row : rows) {
        Source& s = data.sources.emplace_back();
        s.name = str(row,"name");
        int crs = 0;
        if (!integer(get(row,"year"),s.year,1,9999) || (row.find("priority") && !integer(get(row,"priority"),s.priority,-10000,10000)))
            return net.fail(s.name,"needs a year and integer priority");
        s.columns = get(row,"columns");
        s.defaults = get(row,"defaults");
        if ((row.find("columns") && !object(s.columns)) || (row.find("defaults") && !object(s.defaults)))
            return net.fail(s.name,"needs objects for columns and defaults");
        if (s.columns.as_object().size() > 64 || s.defaults.as_object().size() > 64)
            return net.fail(s.name,"exceeds the attribute limit");
        for (const auto& [name,v] : s.columns.as_object()) if (!bounded(v.as_string(),64)) return net.fail(s.name,"has an invalid column name");
        if (!row.find("file")) continue;
        if ((row.find("crs") && !integer(get(row,"crs"),crs,1,1000000)) || crs != data.frame.crs)
            return net.fail(s.name,"does not match world projection "+std::to_string(data.frame.crs));
        const auto& file = str(row,"file");
        const auto it = std::find_if(input.files.begin(),input.files.end(),[&](const SurveyFile& f){ return f.path == file; });
        if (!bounded(file,512) || it == input.files.end() || !paths.insert(file).second) return net.fail(s.name,"needs a distinct input file");
        total += it->text.size();
        if (total > 4*max_bytes) return net.fail(s.name,"exceeds 32 MiB of sources");
        if (!read_source(data,s,file,it->text,net.problems)) return false;
    }
    if (paths.empty() || paths.size() != input.files.size()) return net.fail("lines","must match the files of the source table");
    XZ low{1e8,1e8}, high{-1e8,-1e8};
    double off = 0;
    std::string outside;
    for (const auto& f : data.features) {
        for (const auto p : f.path) {
            low = {std::min(low.x,p.x),std::min(low.z,p.z)};
            high = {std::max(high.x,p.x),std::max(high.z,p.z)};
            if (data.frame.crs && f.role() == "way") {
                const auto distance = length(p-XZ{std::clamp(p.x,lo.x,hi.x),std::clamp(p.z,lo.z,hi.z)});
                if (distance > off) { off = distance; outside = key(f); }
            }
        }
    }
    report.set("bounds",Object{{"min",pair(low)},{"max",pair(high)},{"centreDistance",mm(length((high+low-hi-lo)*0.5))},
                               {"outside",mm(off)},{"crs",data.frame.crs}});
    if (low.x > high.x) return net.fail("lines","needs at least one centre line");
    if (off > limit) return net.fail(outside,"lies "+decimal(off)+" m outside the terrain, beyond "+decimal(limit)+" m. Check the projection");
    net.base.extra.emplace_back("survey",table);
    for (const auto& row : data.features) {
        if (row.role() == "way" && !centre(net,row,kinds,load_kind)) return false;
        if (row.role() == "thing" && !thing(net,row)) return false;
    }
    return !net.roads.empty() || net.fail("lines","needs at least one centre line");
}
}  // namespace
}  // namespace jage::roads::survey

namespace jage::roads {
using namespace survey;

const Value& survey_table(const Document& base) { return field(base.extra,"survey"); }

bool survey_credits(const Value& table, Array& credits, Problems& problems) {
    const auto& sources = get(table,"sources").as_array();
    if (sources.empty() || sources.size() > 64) {
        problems.push_back({"table","sources","The survey table needs one to 64 sources."});
        return false;
    }
    std::set<std::string> names;
    for (const auto& source : sources) {
        const auto& id = str(source,"name");
        if (!bounded(id) || id.contains('/') || !names.insert(id).second ||
            !bounded(str(source,"licence"),256) || !bounded(str(source,"credit"),2048)) {
            problems.push_back({id,"licence",id+" needs a unique source name, a licence and a credit line."});
            return false;
        }
        credits.emplace_back(Object{{"name",id},{"licence",str(source,"licence")},{"credit",str(source,"credit")}});
    }
    return true;
}

namespace {
using Items = std::map<std::string,const Value*>;
Items index_items(const Value& root) {
    Items items;
    for (Text list : lists) if (list != "edits") {
        const auto& items_in_list = get(root,list).as_array();
        for (const auto& item : items_in_list) {
            const auto& id = str(item,"id");
            items[id] = &item;
            const auto& points = get(item,"points").as_array();
            if (list == "ways") for (const auto& p : points) items[id+"."+str(p,"id")] = &p;
        }
    }
    return items;
}

void changes(const Document& base, const Document* previous, const Document& hand, Value& report) {
    const auto before = previous ? encode(*previous) : Value{};
    const auto after = encode(base);
    const auto old = index_items(before), current = index_items(after);
    Array added, moved, gone, edits;
    for (const auto& [id,row] : current) {
        if (id.contains('.')) continue;
        const auto it = old.find(id);
        if (it == old.end()) added.emplace_back(id);
        else if (compact(*it->second) != compact(*row)) moved.emplace_back(id);
    }
    for (const auto& [id,row] : old) if (!id.contains('.') && !current.contains(id)) gone.emplace_back(id);
    for (const auto& edit : hand.edits) {
        const auto& id = str(edit,"on");
        const auto found = current.find(id);
        if (found == current.end()) {
            edits.emplace_back(Object{{"on",id},{"case","gone"}});
            continue;
        }
        if (edit.find("drop")) edits.emplace_back(Object{{"on",id},{"case","kept"}});
        const auto& fields = get(edit,"set").as_object();
        for (const auto& [name,mine] : fields) {
            const auto& now = get(*found->second,name);
            const auto& was = get(get(edit,"was"),name);
            const char* state = compact(now) == compact(mine) ? "matched" : compact(now) == compact(was) ? "kept" : "conflict";
            edits.emplace_back(Object{{"on",id},{"field",name},{"case",state},{"was",was},{"survey",now},{"hand",mine}});
        }
    }
    report.set("new",std::move(added));
    report.set("gone",std::move(gone));
    report.set("moved",std::move(moved));
    report.set("edits",std::move(edits));
}
}  // namespace

bool import_survey(const SurveyInput& input, SurveyResult& out, Problems& problems) {
    return survey::import_with_kinds(input,out,problems,{});
}

bool survey::import_with_kinds(const SurveyInput& input, SurveyResult& out, Problems& problems, const LoadKind& load_kind) {
    JAGE_PROFILE_ZONE("roads.import", "roads");
    Network net(problems);
    out.report = Object{};
    if (write_line(input.table).size() > 262144) return net.fail("table","exceeds 256 KiB");
    Kinds kinds = input.kinds;
    if (!load(net,input,out.report,kinds,load_kind) || !widths(net) || !connect(net,input.previous,input.hand) ||
        !observations(net,input.previous)) return false;
    const auto bytes = write(net.base);
    Document checked;
    if (!read(bytes,checked,problems,kinds)) return false;
    for (const auto& way : checked.ways) {
        const auto* kind = find_kind(way.kind,kinds);
        if (!kind || Line::build(way,*kind,[](XZ){ return 0.; },problems).length() <= 0) return false;
    }
    net.base = {};
    const Document empty;
    const Document& hand = input.hand ? *input.hand : empty;
    if (input.hand) {
        auto copy = hand;
        reconcile(copy,std::span<const Document>(&checked,1),problems,kinds);
        if (has_errors(problems)) return false;
    }
    changes(checked,input.previous,hand,out.report);
    out.report.set("joined",std::move(net.joins));
    out.report.set("review",survey_review(checked,hand));
    out.base = std::move(checked);
    return true;
}
}  // namespace jage::roads
