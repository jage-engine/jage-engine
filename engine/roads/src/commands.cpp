#include "detail.hpp"
#include "survey_data.hpp"
#include "rail_service.hpp"

#include <set>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/roads/survey.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/roads/barrier.hpp"
#include "jage/roads/junction.hpp"
#include "jage/roads/line.hpp"
#include "jage/roads/street.hpp"
#include "jage/scripting/service.hpp"

namespace jage::roads {
namespace {
using namespace detail;

Value result(const Problems& problems) {
    Array issues;
    for (const auto& p : problems) {
        const char* level = p.level == Level::error ? "error" : p.level == Level::warning ? "warning" : "info";
        issues.emplace_back(Object{{"level",level},{"item",p.item},{"field",p.field},{"sentence",p.sentence}});
    }
    return Object{{"ok",!has_errors(problems)},{"problems",std::move(issues)}};
}

struct Files {
    std::string root;
    std::vector<Kind> kinds;
    std::set<std::string> seen;
    std::size_t remaining = 4 * max_bytes;

    bool load(Text path, bool main, std::string& text, Problems& problems) {
        std::vector<std::uint8_t> bytes;
        const auto limit = std::min(max_bytes, remaining);
        const bool ok = main ? platform::read_file_bounded(path,limit,bytes) :
                               platform::read_file_below(root,path,limit,bytes);
        if (!ok || bytes.empty()) {
            problems.push_back({"file","path",std::string(path) + " must be a readable nonempty file within the size limit."});
            return false;
        }
        remaining -= bytes.size();
        text.assign(bytes.begin(),bytes.end());
        return true;
    }

    bool load_kind(const std::string& name, Problems& problems) {
        if (!kind_name(name) || !seen.insert(name).second) return true;
        if (seen.size() > 256) {
            problems.push_back({"file","kind","file.kind permits at most 256 distinct kinds."});
            return false;
        }
        const auto file = "roads/kinds/" + name + ".waykind.json";
        if (!platform::exists(root + "/" + file)) return true;
        Kind kind;
        std::string body;
        if (!load(file,false,body,problems) || !read_kind(body,kind,problems)) return false;
        if (kind.name != name) {
            problems.push_back({name,"name",file + " needs the kind name " + name + "."});
            return false;
        }
        kinds.push_back(std::move(kind));
        return true;
    }

    bool network(Text path, bool main, Document& out, Problems& problems) {
        std::string text;
        Value json;
        if (!load(path,main,text,problems) || !parse_file(text,"jage-network",json,problems)) return false;
        for (Text key : {"ways","fields"}) {
            const auto& rows = get(json,key).as_array();
            for (const auto& row : rows) if (!load_kind(str(row,"kind"),problems)) return false;
        }
        return decode(json,out,problems,kinds);
    }
};

bool import_files(std::span<const Text> args, SurveyResult& out, Problems& problems) {
    const auto fail = [&](Text field, std::string message) {
        problems.push_back({"import",std::string(field),std::move(message)});
        return false;
    };
    Files files;
    files.root = platform::resolved_path(args[1]);
    Document hand, previous;
    if (files.root.empty() || !args[2].starts_with("roads/") || !args[2].ends_with(".network.json"))
        return fail("network","Give a project and a roads/*.network.json hand file.");
    if (!files.network(args[2],false,hand,problems)) return false;
    if (hand.base.size() != 1) return fail("base","Name exactly one survey base in the hand file.");
    const auto& base = hand.base.front();
    const auto destination = platform::join(files.root,base);
    const bool exists = platform::exists(destination);
    if (exists) {
        if (!files.network(base,false,previous,problems)) return false;
        if (!previous.base.empty() || !previous.edits.empty() || !object(survey_table(previous)))
            return fail("base",base+" is not an imported survey. Choose a new base path.");
    }
    SurveyInput input;
    input.hand = &hand;
    if (exists) input.previous = &previous;
    input.table = survey_table(previous);
    std::vector<Text> paths;
    bool lines = false;
    for (std::size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--table" && i+1 < args.size()) {
            std::string text;
            ParseError error;
            if (!files.load(args[++i],false,text,problems)) return false;
            if (text.size() > 262144 || !parse(text,input.table,error) || !object(input.table))
                return fail("table","The import table needs a JSON object up to 256 KiB.");
            lines = false;
        } else if (args[i] == "--lines") lines = true;
        else if (!lines || args[i].starts_with("--")) return fail("lines","Use --lines followed by project paths.");
        else paths.push_back(args[i]);
    }
    if (!object(input.table)) return fail("table","The first import needs --table.");
    if (paths.empty() || paths.size() > 64) return fail("lines","Give one to 64 source paths.");
    if (input.table.find("world")) {
        std::string text;
        ParseError error;
        if (!files.load(str(input.table,"world")+"/scene.json",false,text,problems)) return false;
        if (!parse(text,input.world,error)) return fail("world","The world needs a readable scene.json.");
    }
    std::vector<std::string> bodies(paths.size());
    std::vector<SurveyFile> sources;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (!files.load(paths[i],false,bodies[i],problems)) return false;
        sources.push_back({paths[i],bodies[i]});
    }
    input.files = sources;
    const auto load_kind = [&](const std::string& name, Kinds& kinds) {
        if (!files.load_kind(name,problems)) return false;
        kinds = files.kinds;
        return true;
    };
    if (!survey::import_with_kinds(input,out,problems,load_kind) || has_errors(problems)) return false;
    const auto text = write(out.base);
    if (!exists && platform::exists(destination)) return fail("base",base+" appeared during import. Read it again.");
    std::string why;
    if (!platform::write_file_below(files.root,base,{reinterpret_cast<const std::uint8_t*>(text.data()),text.size()},why,true))
        return fail("base","Could not replace "+base+". "+why);
    out.report.set("baseChanged",base);
    core::emit(core::Severity::Info,"roads","Network base changed. Reload "+base+".");
    return true;
}

Value imported(SurveyResult& out, const Problems& problems, bool include_base) {
    auto answer = result(problems);
    if (include_base && !has_errors(problems)) answer.set("base",write(out.base));
    answer.set("report",std::move(out.report));
    return answer;
}

Array credits(const Document& hand, std::span<const Document> surveys, Problems& problems) {
    Array rows;
    const auto add = [&](const Document& d) {
        const auto& table = survey_table(d);
        if (!table.is_null()) survey_credits(table,rows,problems);
    };
    add(hand);
    for (const auto& d : surveys) add(d);
    return rows;
}

Array review(const Document& hand, std::span<const Document> surveys, Problems& problems) {
    if (has_errors(problems)) return {};
    if (surveys.empty() && hand.edits.empty()) return survey_review(hand,hand);
    Document copy = hand;
    const auto base = reconcile(copy,surveys,problems);
    if (has_errors(problems)) return {};
    return survey_review(base,hand);
}

Value barriers(const Document& d, Kinds kinds, Problems& problems, const Value* request) {
    Barriers built;
    const double height = request ? get(*request,"ground").as_double() : 0;
    if (request && request->find("ground") && !number(get(*request,"ground")))
        Fields{*request,"request",problems}.bad("ground","a height");
    if (has_errors(problems) || !build_barriers(d,kinds,[height](XZ) { return height; },built,problems,!request))
        return result(problems);
    auto answer = result(problems);
    Array gates;
    for (const auto& g : built.gates)
        gates.emplace_back(Object{{"owner",g.owner},{"pivot",Array{g.pivot.at.x,g.pivot.y,g.pivot.at.z}},{"width",g.width}});
    answer.set("gates",std::move(gates));
    answer.set("ways",static_cast<std::uint64_t>(d.ways.size()));
    answer.set("posts",static_cast<std::uint64_t>(built.posts.size()));
    answer.set("spans",static_cast<std::uint64_t>(built.spans.size()));
    if (request) {
        Array collision;
        for (const auto& span : built.spans) {
            const auto& a = span.from;
            const auto& b = span.to;
            collision.emplace_back(Array{a.left.x,a.left.z,a.right.x,a.right.z,a.bottom,a.top,
                                         b.left.x,b.left.z,b.right.x,b.right.z,b.bottom,b.top,
                                         static_cast<std::uint64_t>(span.part),static_cast<int>(span.mask)});
        }
        answer.set("collision",std::move(collision));
    } else {
        std::uint64_t triangles = 0;
        for (const auto& item : built.draws) triangles += item.second.indices.size()/3;
        answer.set("draws",static_cast<std::uint64_t>(built.draws.size()));
        answer.set("triangles",triangles);
        answer.set("bytes",built.held_bytes());
    }
    return answer;
}

Value street_result(const Document& d, Kinds kinds, Problems& problems, double ground = 0) {
    StreetReview review;
    const auto street = build_street(d,kinds,[ground](XZ) { return ground; },problems,StreetLevel::near_view,review);
    auto answer = result(problems);
    answer.set("ways",static_cast<std::uint64_t>(d.ways.size()));
    answer.set("triangles",static_cast<std::uint64_t>(street.triangles()));
    answer.set("draws",static_cast<std::uint64_t>(street.draws()));
    answer.set("meshBytes",street.mesh_bytes());
    Array feet, contacts;
    for (std::size_t i = 0; i < review.feet.size(); ++i) {
        const auto& t = review.feet[i];
        Value foot = Object{{"id",t.id},{"at",Array{t.at.x,t.at.z}},{"height",ground+t.lift},{"building",t.building},
                            {"asked",answer_name(t.answer)},{"lane",t.lane},{"clear",t.clear}};
        if (i < review.answers.size()) foot.set("answer",answer_name(review.answers[i].done));
        feet.push_back(std::move(foot));
    }
    for (const auto& c : review.contacts)
        contacts.emplace_back(Object{{"id",review.feet[c.thing].id},{"on",review.arms[c.arm]},{"metre",c.metre},
                                     {"answer",answer_name(c.answer)},{"inLane",c.in_lane}});
    answer.set("feet",std::move(feet));
    answer.set("contacts",std::move(contacts));
    Array drains;
    for (const auto& inlet : street.inlets)
        drains.emplace_back(Object{{"at",Array{inlet.at.x,inlet.height,inlet.at.z}},{"width",inlet.width},{"cover",inlet.cover}});
    answer.set("inlets",std::move(drains));
    return answer;
}

Value railway_result(const Document& d, Kinds kinds, Problems& problems, double ground, double seconds, bool keep) {
    auto report = rail_report(d,kinds,problems,ground,seconds,keep);
    auto answer = result(problems);
    if (object(report)) for (auto& [key,v] : report.as_object()) answer.set(key,std::move(v));
    return answer;
}

Value control(std::uint64_t id, Text way, Text field, bool on, double seconds) {
    Problems problems;
    auto reply = rail_control(id,way,field,on,seconds,problems);
    auto answer = result(problems);
    if (object(reply)) for (auto& [key,v] : reply.as_object()) answer.set(key,std::move(v));
    return answer;
}

int command(std::span<const Text> args) {
    if (args.size() >= 3 && args[0] == "import") {
        SurveyResult out;
        Problems problems;
        const bool ok = import_files(args,out,problems);
        core::command_result(write_line(imported(out,problems,false)));
        return ok ? 0 : 1;
    }
    const bool keep = args.size() == 3 && args[0] == "railway-control";
    const bool railway = keep || (args.size() >= 2 && args.size() <= 4 && args[0] == "railway");
    if (!railway && (args.size() != 2 || !one(args[0],{"check","show","credits","street","barriers"}))) {
        core::command_result("usage: jage network check|show|credits|street|barriers <file.network.json> | railway <file.network.json> [seconds [edits.json]] | railway-control <file.network.json> <controls.json> | import <project> <network> --lines <files> [--table <file>]\n");
        return 2;
    }
    Files files;
    const auto path = platform::absolute_path(args[1]);
    const auto pos = path.rfind("/roads/");
    files.root = platform::canonical_path(pos == std::string::npos ? "." : path.substr(0,pos));
    Document hand;
    Problems problems;
    files.network(path,true,hand,problems);
    std::vector<Document> surveys;
    for (const auto& base : hand.base) {
        auto& survey = surveys.emplace_back();
        files.network(base,false,survey,problems);
        if (!survey.base.empty() || !survey.edits.empty())
            problems.push_back({base,"base",base + " must be a survey without bases or hand edits."});
    }
    if (args[0] == "credits") {
        auto rows = credits(hand,surveys,problems);
        auto answer = result(problems);
        answer.set("credits",std::move(rows));
        core::command_result(write_line(answer));
        return has_errors(problems) ? 1 : 0;
    }
    Value seconds;
    if (!keep && railway && args.size() >= 3) {
        ParseError error;
        if (!parse(args[2],seconds,error) || !number(seconds,0))
            problems.push_back({"network","seconds","Give seconds since departure from 0 to 100000000."});
        if (args.size() == 4 && !has_errors(problems)) {
            Value changes;
            std::string text;
            if (!files.load(args[3],true,text,problems) || !parse(text,changes,error) || !array(changes) ||
                changes.as_array().size() > 256)
                problems.push_back({"network","edits","Supply a JSON array with at most 256 road edits."});
            else for (const auto& change : changes.as_array())
                if (!edit(hand,change,problems,files.kinds,surveys)) break;
        }
    }
    const auto merged = surveys.empty() && hand.edits.empty() ? hand : reconcile(hand,surveys,problems,files.kinds);
    if (railway) {
        auto answer = railway_result(merged,files.kinds,problems,0,seconds.as_double(),keep);
        if (keep && answer.find("handle")) {
            const auto id = get(answer,"handle").as_uint();
            Value changes;
            std::string text;
            ParseError error;
            Array applied;
            if (!files.load(args[2],true,text,problems) || !parse(text,changes,error) || !array(changes) || changes.as_array().size() > 256)
                problems.push_back({"network","controls","Supply an array of at most 256 railway controls."});
            else for (const auto& change : changes.as_array()) {
                const auto& time = get(change,"seconds");
                if (!number(time,0,1e10) || get(change,"on").type() != Type::Bool) {
                    problems.push_back({"network","controls","Give seconds, way, field and a boolean on setting."});
                    break;
                }
                auto event = rail_control(id,str(change,"way"),str(change,"field"),get(change,"on").as_bool(),time.as_double(),problems);
                if (!object(event)) break;
                event.erase("handle");
                applied.push_back(std::move(event));
            }
            rail_release(id);
            answer.erase("handle");
            answer.set("controls",std::move(applied));
            auto status = result(problems);
            for (auto& [key,v] : status.as_object()) answer.set(key,std::move(v));
        }
        if (!has_errors(problems) && args.size() == 4) answer.set("hand",encode(hand));
        core::command_result(write_line(answer));
        return has_errors(problems) ? 1 : 0;
    }
    if (args[0] == "street") {
        core::command_result(write_line(street_result(merged,files.kinds,problems)));
        return has_errors(problems) ? 1 : 0;
    }
    if (args[0] == "check") check_features(merged,files.kinds,problems);
    Value answer = args[0] == "barriers" ? barriers(merged,files.kinds,problems,nullptr) : result(problems);
    answer.set("ways",static_cast<std::uint64_t>(merged.ways.size()));
    if (args[0] == "show") {
        answer.set("network",encode(merged));
        answer.set("review",survey_review(merged,hand));
    }
    core::command_result(write_line(answer));
    return has_errors(problems) ? 1 : 0;
}

Value query(const Value& request, const Document& d, Problems& problems) {
    const auto& id = str(request,"way");
    Ground ground;
    if (number(get(request,"ground"))) ground = [&](XZ) { return get(request,"ground").as_double(); };
    auto lines = build_lines(d,{},ground,problems);
    auto it = lines.find(id);
    if (it == lines.end()) {
        Fields{request,"request",problems}.bad("way","a resolved way id");
        return result(problems);
    }
    auto& line = it->second;
    if (auto* offset = request.find("offset")) line = line.parallel(offset->as_double(),problems);
    double m = get(request,"metre").as_double();
    if (const auto* at = request.find("place")) {
        const auto place = parse_place(at->as_string());
        const auto distance = place ? line.metres(*place) : std::nullopt;
        if (!distance) Fields{request,id,problems}.bad("place","a point on this way");
        else m = *distance;
    }
    const auto& point = get(request,"nearest");
    Nearest n;
    if (coordinate(point)) {
        n = line.nearest({point.as_array()[0].as_double(),point.as_array()[1].as_double()});
        m = n.metre;
    }
    const auto s = line.at(m);
    auto answer = result(problems);
    answer.set("length",line.length());
    answer.set("metre",m);
    answer.set("place",write_place(line.place(m)));
    answer.set("sideways",n.sideways);
    answer.set("distance",n.distance);
    answer.set("position",Array{s.position.x,s.height,s.position.z});
    answer.set("direction",Array{s.direction.x,s.direction.z});
    answer.set("bend",s.bend);
    answer.set("climb",s.climb);
    answer.set("left",s.left);
    answer.set("right",s.right);
    if (const auto* error = request.find("error")) {
        Array points;
        for (const auto& p : line.points(error->as_double())) points.emplace_back(Array{p.x,p.z});
        answer.set("points",std::move(points));
    }
    return answer;
}

std::uint32_t service(scripting::TextOutput out, JageWorld*, const char* data, std::uint32_t size) {
    if (data && size && data[0] == '[') return rail_sample(out,Text(data,size));
    Value r;
    ParseError error;
    if (!data || size > max_bytes || !parse(Text(data,size),r,error) || !object(r))
        return out.copy(R"({"ok":false,"error":"expected a bounded request object"})");
    const auto& op = str(r,"op");
    Problems problems;
    if (op == "rail-control") {
        if (!number(get(r,"seconds"),0,1e10) || get(r,"on").type() != Type::Bool)
            return out.copy(R"({"ok":false,"error":"Give a time and a boolean setting."})");
        return out.copy(write_line(control(get(r,"handle").as_uint(),str(r,"way"),str(r,"field"),
                                           get(r,"on").as_bool(),get(r,"seconds").as_double())));
    }
    if (op == "rail-release")
        return out.copy(write_line(Object{{"ok",rail_release(get(r,"handle").as_uint())}}));
    if (op == "hand-id" || op == "survey-id") {
        const auto& letter = str(r,"letter");
        const auto id = letter.size() != 1 ? std::string{} : op == "hand-id" ? hand_id(letter[0]) :
            survey_id(letter[0],str(r,"source"),get(r,"number").as_uint(),static_cast<std::uint32_t>(get(r,"part").as_uint()));
        return out.copy(write_line(Object{{"ok",!id.empty()},{"id",id}}));
    }
    std::vector<Kind> kinds;
    if (op == "railway" && r.find("kinds")) {
        const auto& list = get(r,"kinds");
        if (!array(list) || list.as_array().size() > 256)
            Fields{r,"request",problems}.bad("kinds","an array of at most 256 way kinds");
        else for (const auto& row : list.as_array()) {
            Kind kind;
            if (!read_kind(string(row) ? row.as_string() : write_line(row),kind,problems)) break;
            if (find_kind(kind.name,kinds)) {
                problems.push_back({kind.name,"name","Use a distinct project kind name."});
                break;
            }
            kinds.push_back(std::move(kind));
        }
        if (has_errors(problems)) return out.copy(write_line(result(problems)));
    }
    Document hand;
    const auto load = [&](const Value& v, Document& d) {
        return read(string(v) ? v.as_string() : write_line(v),d,problems,kinds);
    };
    if (op == "import") {
        SurveyInput input;
        SurveyResult survey;
        Document previous;
        if (r.find("network") && !load(get(r,"network"),hand)) return out.copy(write_line(imported(survey,problems,true)));
        input.hand = &hand;
        if (r.find("previous")) {
            if (!load(get(r,"previous"),previous)) return out.copy(write_line(imported(survey,problems,true)));
            input.previous = &previous;
        }
        input.table = r.find("table") ? get(r,"table") : survey_table(previous);
        input.world = get(r,"world");
        std::vector<SurveyFile> files;
        const auto& bodies = get(r,"files").as_object();
        for (const auto& [path,body] : bodies) files.push_back({path,body.as_string()});
        input.files = files;
        import_survey(input,survey,problems);
        return out.copy(write_line(imported(survey,problems,true)));
    }
    if (!load(get(r,"network"),hand)) return out.copy(write_line(result(problems)));
    std::vector<Document> surveys;
    const auto& inputs = get(r,"surveys").as_array();
    for (const auto& v : inputs) {
        if (surveys.size() == 64) { Fields{r,"request",problems}.bad("surveys","at most 64 surveys"); break; }
        load(v,surveys.emplace_back());
    }
    if (op == "review" || op == "credits") {
        auto rows = op == "credits" ? credits(hand,surveys,problems) : review(hand,surveys,problems);
        auto answer = result(problems);
        answer.set(op,std::move(rows));
        return out.copy(write_line(answer));
    }
    if (op == "edit" && !edit(hand,get(r,"edit"),problems,{},surveys)) return out.copy(write_line(result(problems)));
    if (!one(op,{"edit","line","check","show","reconcile","street","barriers","railway"})) Fields{r,"request",problems}.bad("op","a road operation");
    const auto d = reconcile(hand,surveys,problems,kinds);
    if (op == "check") check_features(d,{},problems);
    if (op == "barriers") return out.copy(write_line(barriers(d,{},problems,&r)));
    if (op == "railway") {
        const bool keep = get(r,"keep").as_bool() && out.owned != nullptr;
        return out.copy(write_line(railway_result(d,kinds,problems,get(r,"ground").as_double(),get(r,"seconds").as_double(),keep)));
    }
    if (op == "street") return out.copy(write_line(street_result(d,{},problems,get(r,"ground").as_double())));
    if (op == "line") return out.copy(write_line(query(r,d,problems)));
    auto answer = result(problems);
    if (op != "check") {
        answer.set("hand",write(hand));
        answer.set("network",write(d));
    }
    return out.copy(write_line(answer));
}

bool probe() {
    Document d;
    Problems problems;
    if (!read(R"({"format":"jage-network","version":1,"ways":[{"id":"w","kind":"lane","from":null,"to":null,"points":[{"id":"a","at":[0,0],"y":1},{"id":"b","at":[8,0],"y":1}]}]})",d,problems)) return false;
    const auto lines = build_lines(d,{}, {},problems);
    return lines.size() == 1 && lines.begin()->second.at(4).position.x == 4 && problems.empty();
}

// A fork on a slope with a pillar in it and a crossing over one arm.
bool probe_junction() {
    Junction in;
    const auto arm = [&](std::string id, double x, double z, double width) {
        Arm a;
        a.id = std::move(id);
        a.goes_on_end = true;
        a.walk_left = a.walk_right = 2;
        for (int i = 0; i <= 25; ++i) a.points.push_back({2.0 * i, {x * 2.0 * i, z * 2.0 * i}, {x, z}, width / 2, width / 2});
        a.height = [climb = 0.04 * x + 0.02 * z](double m) { return WantedHeight{climb * m, climb, false}; };
        in.arms.push_back(std::move(a));
    };
    arm("main", -1, 0, 7);
    arm("left", 0.96, -0.28, 6);
    arm("right", 0.96, 0.28, 6);
    Thing pillar;
    pillar.id = "pillar";
    pillar.at = {12, 0};
    pillar.radius = 0.5;
    in.things.push_back(pillar);
    in.crossings.push_back({"crossing", {{-20, 6}, {-20, -6}}});
    const JunctionSurface s = build_junction(in);
    core::set_probe_metric("vertices", s.vertices.size());
    core::set_probe_metric("triangles", s.triangles.size() / 3);
    core::set_probe_metric("bytes", s.held_bytes());
    core::set_probe_metric("faults", s.faults.size());
    return !s.triangles.empty() && check_surface(s).sound() && s.faults.empty() && s.sweeps.size() == 3;
}
}  // namespace

core::json::Value control_railway(std::uint64_t id, std::string_view way, std::string_view field, bool on, double seconds, Problems& problems) {
    return detail::rail_control(id,way,field,on,seconds,problems);
}
}  // namespace jage::roads

JAGE_COMMAND("network", "roads", "import surveyed roads, check a network, show changes, list credits, build streets, barriers or railway routes",
             "check <file.network.json> | show <file.network.json> | credits <network> | street <file.network.json> | barriers <file.network.json> | railway <file.network.json> [seconds [edits.json]] | railway-control <file.network.json> <controls.json> | import <project> <network> --lines <files> [--table <file>]", &jage::roads::command, None,
             {.paths = "lines table"});
JAGE_SCRIPT_SERVICE("roads", "Road network document operations and line samples (manual 60)", &jage::roads::service);
JAGE_TEST_SCENE_PROBE("junction", "roads", &jage::roads::probe_junction);
JAGE_TEST_SCENE_PROBE("road-line", "roads", &jage::roads::probe);
