#include "road_window.hpp"
#include "held_prefabs.hpp"

#include <algorithm>
#include <cmath>
#include <set>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/platform/file.hpp"
#include "jage/roads/survey.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor::road_window {
State& state(Session& s) {
    auto& slot = s.command_state("roads");
    if (!slot) slot = std::make_unique<State>();
    auto& st = static_cast<State&>(*slot);
    if (st.project != s.project_revision()) {
        st = State{};
        st.project = s.project_revision();
    }
    return st;
}

const roads::Way* Drawing::way(std::string_view id) const {
    for (const auto& w : network.ways) if (w.id == id) return &w;
    return nullptr;
}

Handle Drawing::place(const Value& row) const {
    const auto& id = str(row,"on");
    if (const auto* t = foot(id)) return {id,{},t->at};
    for (const auto& a : network.areas) if (str(a,"id") == id) {
        for (const auto& h : handles) if (h.id == str(a,"node")) return h;
    }
    if (const auto it = lines.find(id); it != lines.end()) {
        const double m = row.find("point") ? field(row,"point").as_double() :
            0.5 * (field(row,"from").as_double()+field(row,"to").as_double());
        const auto origin = stations.find(id);
        const auto p = it->second.at(row.find("point") && origin != stations.end() ? m-origin->second : m);
        return {id,id,p.position};
    }
    for (const auto& h : handles) if (h.id == id) return h;
    return {};
}

namespace {
void traces(Drawing& d, const roads::Document& base, const roads::Ground& ground) {
    roads::Problems issues;
    const auto lines = roads::build_lines(base,d.kinds,ground,issues);
    // Kerb intervals retain the survey length of each piece before hand edits.
    using End = std::pair<std::string,std::string>;
    struct Piece { std::string id, next; double length; };
    std::map<End,Piece> pieces;
    std::set<End> incoming;
    for (const auto& w : base.ways) {
        const auto it = lines.find(w.id);
        if (it == lines.end()) continue;
        const auto& line = it->second;
        d.survey.push_back({line.points(0.03)});
        std::string source, record;
        for (const auto& [key,v] : w.extra) {
            if (key == "source") source = v.as_string();
            if (key == "record") record = v.as_string();
        }
        double extent = 0;
        for (const auto& [key,edges] : w.extra) if (key == "kerbs") for (const auto& edge : edges.as_array()) {
            const bool left = str(edge,"side") == "left";
            const double a = field(edge,"from").as_double(), b = field(edge,"to").as_double();
            extent = std::max(extent,b);
            Trace path;
            path.broken = str(edge,"state") != "measured";
            const int count = static_cast<int>(std::clamp(std::ceil((b-a)*2),1.,4096.));
            for (int i = 0; i <= count; ++i) {
                const auto p = line.at(a+(b-a)*i/count);
                const double across = left ? p.left : -p.right;
                path.points.push_back({p.position.x+across*p.direction.z,p.position.z-across*p.direction.x});
            }
            d.survey.push_back(std::move(path));
        }
        if (!record.empty()) {
            const auto group = source+"/"+record;
            const End start{group,w.from.as_string()};
            pieces[start] = {w.id,w.to.as_string(),extent > 0 ? extent : line.length()};
            if (!w.to.as_string().empty()) incoming.emplace(group,w.to.as_string());
        }
    }
    for (const auto& [start,first] : pieces) {
        if (incoming.contains(start)) continue;
        double station = 0;
        const auto* part = &first;
        while (d.stations.emplace(part->id,station).second) {
            station += part->length;
            if (part->next.empty()) break;
            const auto next = pieces.find({start.first,part->next});
            if (next == pieces.end()) break;
            part = &next->second;
        }
    }
    for (const auto& a : base.areas) {
        const auto& corners = field(a,"surveyCorners").as_array();
        for (const auto& c : corners) {
            Trace trace;
            trace.broken = str(c,"state") != "measured";
            const auto& points = field(c,"line").as_array();
            for (const auto& v : points) trace.points.push_back(position(v));
            d.survey.push_back(std::move(trace));
        }
    }
}

void derive(Drawing& d, const roads::Ground& ground) {
    JAGE_PROFILE_ZONE("editor.roads.derive","editor");
    d.rebuild(ground);
    for (const auto& base : d.surveys) {
        traces(d,base,ground);
        for (auto& row : roads::survey_review(base,d.hand)) d.checks.push_back(std::move(row));
    }
    for (const auto& n : d.network.nodes)
        d.handles.push_back({str(n,"id"),{},position(field(n,"at")),true});
    for (const auto& w : d.network.ways) {
        for (const auto& p : w.points) {
            const auto& end = &p == &w.points.front() ? w.from : w.to;
            if ((&p == &w.points.front() || &p == &w.points.back()) && !end.as_string().empty()) {
                auto i = std::find_if(d.handles.begin(),d.handles.end(),[&](const Handle& h){ return h.id == end.as_string(); });
                if (i != d.handles.end() && p.at.x == i->at.x && p.at.z == i->at.z) {
                    if (i->way.empty()) i->way = w.id;
                    continue;
                }
            }
            d.handles.push_back({w.id+"."+p.id,w.id,p.at});
        }
    }
}

struct Heights {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::string folder, error;
    jage::scene::WorldTerrain terrain;
    jage::scene::WorldGrid grid;
    std::map<std::uint32_t,std::shared_ptr<const std::vector<float>>> tiles;
    bool sealed = false;
    double sample(XZ p) {
        if (!terrain.set) return 0;
        const double x = (p.x-grid.origin_x)/grid.cell, z = (p.z-grid.origin_z)/grid.cell;
        if (!(x >= 0 && z >= 0 && x <= grid.count_x && z <= grid.count_z)) return 0;
        const auto cx = std::min(static_cast<std::uint32_t>(x),grid.count_x-1);
        const auto cz = std::min(static_cast<std::uint32_t>(z),grid.count_z-1);
        const auto n = terrain.samples;
        const auto key = cz*grid.count_x+cx;
        auto it = tiles.find(key);
        if (it == tiles.end()) {
            if (sealed) return 0;
            std::string path;
            jage::terrain::EditTile tile;
            it = tiles.try_emplace(key).first;
            if (root->inside(folder+"/chunks/"+grid.key_of(cx,cz),path,error) &&
                jage::terrain::read_edit_tile(path,terrain,grid,cx,cz,tile,error,root.get()))
                it->second = std::make_shared<const std::vector<float>>(std::move(tile.heights));
        }
        if (!it->second) return 0;
        const auto& data = *it->second;
        if (data.empty()) return 0;
        const double u = (x-cx)*(n-1), v = (z-cz)*(n-1);
        const auto i = std::min(static_cast<std::uint32_t>(u),n-2), j = std::min(static_cast<std::uint32_t>(v),n-2);
        const auto row = [&](std::uint32_t k){ return std::lerp(double(data[k*n+i]),double(data[k*n+i+1]),u-i); };
        return std::lerp(row(j),row(j+1),v-j);
    }
};

struct Work {
    std::shared_ptr<Heights> heights = std::make_shared<Heights>();
    std::shared_ptr<Drawing> d = std::make_shared<Drawing>();
    std::optional<core::ContentHash> old;
    std::string root, path, text, error;
    std::size_t left = 32u<<20;

    bool read(std::string_view file, std::string& body) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file_below(root,file,std::min<std::size_t>(left,8u<<20),bytes) || bytes.empty()) {
            error = "Cannot read " + std::string(file);
            return false;
        }
        left -= bytes.size();
        body.assign(bytes.begin(),bytes.end());
        return true;
    }
    bool load(const CommandArgs& args) {
        JAGE_PROFILE_ZONE("editor.roads.load","editor");
        std::vector<platform::FileInfo> files;
        const auto folder = platform::join(root,"roads/kinds");
        if (platform::exists(folder) && !platform::list_directory_beneath(folder,root,files)) {
            error = "Cannot list roads/kinds";
            return false;
        }
        for (const auto& f : files) if (!f.directory && f.name.ends_with(".waykind.json")) {
            std::string kind;
            if (d->kinds.size() >= 256 || !read("roads/kinds/"+f.name,kind) ||
                !roads::read_kind(kind,d->kinds.emplace_back(),d->problems)) return false;
        }
        if (!args.flag("create")) {
            if (!read(path,text) || !roads::read(text,d->hand,d->problems,d->kinds)) return false;
            old = core::content_hash(text);
        }
        for (const auto& base : d->hand.base) {
            std::string body;
            if (d->surveys.size() >= 64 || !read(base,body)) return false;
            auto& survey = d->surveys.emplace_back();
            if (!roads::read(body,survey,d->problems,d->kinds) || !survey.base.empty() || !survey.edits.empty()) return false;
        }
        if (const auto* op = args.get("edit")) {
            if (!roads::edit(d->hand,*op,d->problems,d->kinds,d->surveys)) return false;
        }
        d->network = roads::reconcile(d->hand,d->surveys,d->problems,d->kinds);
        if (roads::has_errors(d->problems)) return false;
        text = roads::write(d->hand);
        footprints(*d,root);
        derive(*d,[source = heights](XZ at){ return source->sample(at); });
        if (args.get("edit") && roads::has_errors(d->problems)) return false;
        if (!d->street_checks.empty()) {
            State words;
            words.drawing = d;
            for (const auto& [index,detail] : d->street_checks) d->checks[index].set("text",finding_text(words,detail));
        }
        heights->sealed = true;
        if (heights->terrain.set) d->worker_ground = [source = heights]() -> roads::Ground {
            auto copy = std::make_shared<Heights>(*source);
            copy->sealed = false;
            return [copy](XZ at){ return copy->sample(at); };
        };
        if (!heights->error.empty()) d->problems.push_back({"terrain","ground",heights->error,roads::Level::warning});
        return true;
    }
};

const OpenDocument* terrain_world(Session& s) {
    const auto* world = s.world_editing() ? s.document(s.world_editing()->world) : s.active();
    return world && world->doc->terrain().set ? world : nullptr;
}
bool current_world(Session& s, const Drawing& drawing) {
    const auto* world = terrain_world(s);
    return world ? drawing.terrain_source == world->name : drawing.terrain_source.empty();
}

void invalidate(State& st) {
    cancel(st);
    st.range_way.clear();
    st.stretch.clear();
    st.current.reset();
}
void refresh_roads(Session& s) {
    if (!s.find_command_state("roads") || !s.project()) return;
    auto& st = state(s);
    if (st.drawing && !current_world(s,*st.drawing)) {
        invalidate(st);
        st.drawing.reset();
        st.refresh = true;
        s.touch("roads");
    }
    if (st.top && st.drawing && !st.drag.active && !st.pending && !s.playing()) {
        const auto& d = *st.drawing;
        const auto* active = s.active();
        if ((active ? active->name != d.scene_name || active->revision != d.revision : !d.scene_name.empty()) ||
            s.prefab_revision() != d.prefabs || s.assets_revision() != d.assets) st.refresh = true;
    }
    if (!st.refresh || !s.files_running().empty()) return;
    st.refresh = false;
    (void)s.run("roads.open",Object{{"file",st.path}});
}
JAGE_EDITOR_SESSION_HOOK(.name = "roads", .tick = &refresh_roads);

struct Changed final : FileParticipant {
    Session& s;
    std::string path;
    bool first = true, created;
    Changed(Session& in, std::string file, bool fresh) : s(in), path(std::move(file)), created(fresh) {}
    std::optional<FileProblem> refuse(bool) const override { return {}; }
    bool turn(bool forward, OnChange, std::string&) override {
        auto& st = state(s);
        if (!first && st.path == path) {
            invalidate(st);
            st.refresh = !created || forward;
            if (!st.refresh) {
                st.drawing.reset();
                st.top = false;
            }
            s.touch("roads");
        }
        first = false;
        return true;
    }
};

CommandResult network(Session& s, const CommandArgs& a) {
    const bool change = a.command == "roads.edit";
    if (change != (a.flag("create") || a.get("edit") != nullptr)) return CommandResult::fail("Supply a road edit or create a network");
    auto work = std::make_shared<Work>();
    work->path = a.str("file",state(s).path);
    if (!work->path.starts_with("roads/") || !work->path.ends_with(".network.json") ||
        work->path.find_first_of("\\:") != std::string::npos || work->path.contains(".."))
        return CommandResult::fail("Choose a file ending in .network.json in the roads folder");
    const auto root = s.resolved_root();
    if (const auto* world = terrain_world(s)) {
        work->d->terrain_source = world->name;
        auto& h = *work->heights;
        h.root = root;
        h.grid = world->doc->grid();
        h.terrain = world->doc->terrain();
        if (!s.project()->scene_relative(world->name,h.folder,h.error)) return CommandResult::fail(h.error);
    }
    snapshot_objects(s,*work->d);
    return looked_first(s,a.command,a,"Read roads",[work,root,a] {
        work->root = root->resolved();
        if (!work->load(a) && work->error.empty()) {
            const auto& issues = work->d->problems;
            work->error = issues.empty() ? "Invalid road network" : issues.back().sentence;
        }
    },[work,a,change](Session& to){
        if (!work->error.empty()) {
            cancel(state(to));
            state(to).message = work->error;
            to.touch("roads");
            return CommandResult::fail(work->error);
        }
        const auto show = [work,change,a](Session& in) {
            auto& st = state(in);
            const bool another = st.path != work->path || !st.drawing;
            st.path = st.file = work->path;
            if (!current_world(in,*work->d)) {
                invalidate(st);
                st.drawing.reset();
                st.refresh = true;
                in.touch("roads");
                auto r = CommandResult::success(Object{{"file",work->path}});
                if (change) r.value.set("written",true);
                return r;
            }
            if (st.current && st.drawing && *st.current < st.drawing->checks.size()) {
                const auto i = *st.current;
                if (i >= work->d->checks.size() ||
                    core::json::write(st.drawing->checks[i]) != core::json::write(work->d->checks[i])) {
                    st.current.reset();
                    st.next = i;
                }
            }
            st.drawing = work->d;
            st.message.clear();
            st.refresh = false;
            if (another || !change || str(field(a.params,"edit"),"op") == "done" ||
                (st.current && *st.current >= st.drawing->checks.size())) st.current.reset();
            st.pending.reset();
            st.finished.reset();
            st.drag = {};
            if (another) {
                st.along.clear();
                st.whole_row = false;
                st.stretch.clear();
                st.range_way.clear();
                st.draft.reset();
                if (in.frame_loop) (void)in.run("window.show",Object{{"panel","road_profile"}});
                st.top = true;
                st.next = 0;
                st.selected = {};
                if (!st.drawing->handles.empty()) {
                    st.selected = st.drawing->handles.front();
                    st.map.centre = st.selected.at;
                }
            } else {
                for (const auto& h : st.drawing->handles) if (h.id == st.selected.id) st.selected = h;
                if (const auto* foot = st.drawing->foot(st.selected.id)) st.selected.at = foot->at;
            }
            in.touch("roads");
            auto r = CommandResult::success(Object{{"file",work->path},{"checks",work->d->checks}});
            if (change) r.value.set("written",true);
            return r;
        };
        if (!change) return show(to);
        FilePlan plan("Edit roads");
        plan.beside = true;
        plan.write(work->path,std::move(work->text),work->old);
        plan.with(std::make_shared<Changed>(to,work->path,!work->old));
        return files_first(to,"roads.edit",a,std::move(plan),[show](Session& in, const jage::scene::Result& r){
            if (r.ok) return show(in);
            auto& current = state(in);
            cancel(current);
            current.message = r.reason;
            in.touch("roads");
            return CommandResult::fail(r.reason);
        });
    });
}

CommandResult photograph(Session& s, const CommandArgs& a) {
    auto& st = state(s);
    const auto strength = a.num("strength",st.strength);
    if (!(strength >= 0 && strength <= 1)) return CommandResult::fail("Choose a photograph strength between 0 and 1");
    const auto apply = [strength,a](Session& in, CommandResult r) {
        auto& now = state(in);
        if (r.ok) {
            now.show = a.flag("show",true);
            now.strength = strength;
            now.message.clear();
        } else now.message = r.error;
        in.touch("roads");
        return r;
    };
    if (!a.get("file")) return apply(s,CommandResult::success());
    const auto& corners = field(a.params,"corners").as_array();
    if (corners.size() != 4) return CommandResult::fail("Enter the x and z coordinates of both corners");
    for (const auto& n : corners) if (!n.is_number() || std::abs(n.as_double()) > 1e9) return CommandResult::fail("Use world metres");
    auto photo = std::make_shared<Photograph>();
    photo->first = {corners[0].as_double(),corners[1].as_double()};
    photo->last = {corners[2].as_double(),corners[3].as_double()};
    if (photo->first.x >= photo->last.x || photo->first.z >= photo->last.z) return CommandResult::fail("Enter the north-west corner first, then the south-east corner");
    return answer_beside(s,a,"Read photograph",[photo,root = s.resolved_root(),file = a.str("file")] {
        std::vector<std::uint8_t> bytes;
        std::string error;
        if (!platform::read_file_below(root->resolved(),file,64u<<20,bytes)) return CommandResult::fail("Cannot read photograph");
        if (!assets::decode_image_rgba8(bytes,photo->image,error)) return CommandResult::fail(error);
        photo->revision = core::fnv1a64(std::string_view(reinterpret_cast<const char*>(bytes.data()),bytes.size())) | 1u;
        return CommandResult::success();
    },[photo,apply](Session& in, CommandResult r){
        if (r.ok) state(in).photograph = photo;
        return apply(in,std::move(r));
    });
}
std::uint64_t revision(Session& s, std::string_view, bool) {
    const auto& p = state(s).photograph;
    return p ? p->revision : 0;
}
bool pixels(Session& s, std::string_view, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& data) {
    const auto& p = state(s).photograph;
    if (!p) return false;
    width = p->image.width;
    height = p->image.height;
    data = p->image.pixels;
    return true;
}
JAGE_EDITOR_IMAGE_SOURCE("roadplan",&revision,&pixels);

CommandResult operate(Session& s, const CommandArgs& a) {
    std::uint64_t id = 0;
    std::string error;
    if (!a.whole("handle",0,1,kMaxWholeArg,id,error)) return CommandResult::fail(error);
    if (!a.get("on") || a.get("on")->type() != core::json::Type::Bool) return CommandResult::fail("Give a boolean on setting.");
    roads::Problems problems;
    auto reply = roads::control_railway(id,a.str("way"),a.str("field"),a.flag("on"),a.num("seconds",-1),problems);
    if (!problems.empty()) return CommandResult::fail(problems.front().sentence);
    s.touch("roads");
    return CommandResult::success(std::move(reply));
}

CommandResult train_preview(Session& s, const CommandArgs& a) {
    auto& st = state(s);
    if (!st.drawing) return CommandResult::fail("Open a network in Roads");
    const double seconds = a.num("seconds",-1);
    if (!(seconds >= 0 && seconds <= 1e8)) return CommandResult::fail("Give 0 to 100000000 seconds after departure.");
    st.rail_seconds = seconds;
    s.touch("roads");
    return CommandResult::success(Object{{"seconds",seconds}});
}

CommandResult view(Session& s, const CommandArgs& a) {
    auto& st = state(s);
    if (!st.drawing) return CommandResult::fail("Open a network in Roads");
    st.top = a.flag("top",!st.top);
    cancel(st);
    s.touch("roads");
    return CommandResult::success(Object{{"top",st.top}});
}
CommandResult next(Session& s, const CommandArgs& a) {
    auto& st = state(s);
    if (!st.drawing || st.drawing->checks.empty()) return CommandResult::fail("No road checks");
    const auto& checks = st.drawing->checks;
    std::uint64_t i = 0;
    std::string error;
    if (!a.whole("index",st.next%checks.size(),0,checks.size()-1,i,error)) return CommandResult::fail(error);
    cancel(st);
    st.tool = "move";
    const auto& row = checks[static_cast<std::size_t>(i)];
    st.current = static_cast<std::size_t>(i);
    st.next = *st.current+1;
    st.top = true;
    select(s,st.drawing->place(row),true);
    return CommandResult::success(row);
}
CommandResult done(Session& s, const CommandArgs&) {
    auto& st = state(s);
    if (!st.drawing || !st.current || *st.current >= st.drawing->checks.size()) return CommandResult::fail("Choose a road check");
    const auto& row = st.drawing->checks[*st.current];
    Value op = Object{{"op","done"},{"on",str(row,"on")}};
    if (!str(row,"id").empty()) op.set("id",str(row,"id"));
    else if (!str(row,"pair").empty()) op.set("pair",str(row,"pair"));
    else if (!field(row,"pairs").as_array().empty()) op.set("pairs",field(row,"pairs"));
    else return CommandResult::fail("This check has no id or corner pair.");
    if (row.find("foot")) return CommandResult::fail("Move the obstacle or adjust the street to clear this check");
    st.next = *st.current;
    const CommandArgs request{Object{{"file",st.path},{"edit",std::move(op)}},"roads.edit"};
    if (s.saves_beside()) return in_turn(s,request.command,request);
    return s.run(request.command,request.params);
}
constexpr CommandParam open_args[] = {{"file","string","Hand file below roads/",true}};
constexpr CommandParam edit_args[] = {{"file","string","Hand file below roads/"},{"edit","object","Network operation (manual 60)"},{"create","bool","Start a new file"}};
constexpr CommandParam photo_args[] = {{"file","string","Picture below the project"},{"corners","array","North-west and south-east x,z in metres"},
                                       {"show","bool","Show the photograph"},{"strength","number","Opacity from 0 to 1"}};
constexpr CommandParam control_args[] = {{"handle","number","Railway handle in Play",true},{"way","string","Track id",true},
    {"field","string","from, to or gates",true},{"on","bool","Divert or close",true},{"seconds","number","Simulation time",true}};
constexpr CommandParam preview_args[] = {{"seconds","number","Time after departure in simulation seconds",true}};
constexpr CommandParam view_args[] = {{"top","bool","Show the top view, toggle if absent"}};
constexpr CommandParam next_args[] = {{"index","number","Zero-based review row, next if absent"}};
JAGE_EDITOR_COMMAND("roads.open","Open Road Network","Tools","","Read a network and its surveys",open_args,&network,true,false,false,None);
JAGE_EDITOR_COMMAND("roads.edit","Edit Road Network","Tools","","Apply a road operation as one file step",edit_args,&network,true,false,true,None);
JAGE_EDITOR_COMMAND("roads.photograph","Road Photograph","Tools","","Place a photograph in the road view",photo_args,&photograph,true,false,false,None);
JAGE_EDITOR_COMMAND("roads.control","Operate Railway","Tools","","Set a switch or crossing in Play",control_args,&operate,true,false,false,None);
JAGE_EDITOR_COMMAND("roads.train","Preview Train","Tools","","Set the railway preview time",preview_args,&train_preview,true,false,false,None);
JAGE_EDITOR_COMMAND("roads.top","Road Top View","View","Cmd+Shift+T","Toggle between the scene and road plan",view_args,&view,true,false,false,None);
JAGE_EDITOR_COMMAND("roads.next","Next Road Check","Tools","Cmd+Shift+J","Show a survey or street check from above",next_args,&next,true,false,false,None);
JAGE_EDITOR_COMMAND("roads.done","Finish Road Check","Tools","Cmd+Shift+D","Mark this check as corrected in the hand file",{},&done,true,false,false,None);
}  // namespace

void select(Session& s, Handle handle, bool centre) {
    auto& st = state(s);
    st.stretch.clear();
    st.whole_row = false;
    st.selected = std::move(handle);
    if (centre) {
        st.top = true;
        st.map.centre = st.selected.at;
        st.map.zoom = 12;
    }
    s.touch("roads");
}
void edit(Session& s, Value op) {
    (void)s.run("roads.edit",Object{{"file",state(s).path},{"edit",std::move(op)}});
}
}  // namespace jage::editor::road_window
