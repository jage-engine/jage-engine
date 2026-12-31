// model.place: an imported model into the active scene as its node tree, one undoable create; model.import copies a model file in and places it.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "held_prefabs.hpp"
#include "impostor_switch.hpp"
#include "model_tree.hpp"
#include "jage/animation/graph.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/work.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/commands.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

Value triple(float x, float y, float z) { return Value(Array{Value(static_cast<double>(x)), Value(static_cast<double>(y)), Value(static_cast<double>(z))}); }
Value transform(const assets::Vec3& t, const assets::Vec4& r, const assets::Vec3& s) {
    Object o;
    o.emplace_back("position", triple(t.x, t.y, t.z));
    o.emplace_back("rotation", Value(Array{Value(static_cast<double>(r.x)), Value(static_cast<double>(r.y)), Value(static_cast<double>(r.z)), Value(static_cast<double>(r.w))}));
    o.emplace_back("scale", triple(s.x, s.y, s.z));
    return Value(std::move(o));
}
std::string sub_id(const assets::AssetRecord& r, const std::string& name) {
    for (const assets::SubAsset& s : r.subassets) if (s.name == name) return s.id.str();
    return {};
}
// file names keep letters, digits, '-', '_' and '.'; a Blender take such as "Rig|Wave" becomes "Rig_Wave"
std::string file_safe(std::string_view name) {
    std::string out;
    for (const char c : name) out.push_back((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ? c : '_');
    return out.empty() ? std::string("clip") : out;
}
// the graph that plays one clip of a model: `<model>@<clip>.animgraph.json` beside it, written once and shared by every placement
bool clip_graph(Session& s, assets::Database& db, const assets::AssetRecord& r, const std::string& clip, std::string& graph_path, std::string& graph_id, std::string& error, std::string* pending_text = nullptr) {
    const std::string clip_id = sub_id(r, "clip:" + clip);
    if (clip_id.empty()) { error = r.path + " has no clip " + clip; return false; }
    const std::string_view dir = platform::parent_path(r.path);
    std::string stem(platform::file_name(r.path));
    stem = stem.substr(0, stem.rfind('.'));
    // a graph of that name that plays another clip (Rig|Wave and Rig_Wave read the same) leaves the name to it: the clip's id goes into the name
    const auto plays = [&](const std::string& path) {
        std::string text;
        core::json::Value v;
        core::json::ParseError pe;
        animation::Graph g;
        std::vector<std::string> issues;
        std::string full, refusal;
        if (!db.file(path, full, refusal) || !platform::read_text(full, text) || !core::json::parse(text, v, pe) || !animation::graph_from_json(v, g, issues)) return false;
        return std::ranges::any_of(g.motions, [&](const animation::Motion& m) { return m.clip == clip_id; });
    };
    const std::string base_path = (dir.empty() ? std::string() : std::string(dir) + "/") + stem + "@" + file_safe(clip);
    graph_path = base_path + ".animgraph.json";
    if (std::string first; db.file(graph_path, first, error) && platform::exists(first) && !plays(graph_path)) graph_path = base_path + "-" + clip_id + ".animgraph.json";
    std::string file;
    if (!db.file(graph_path, file, error)) return false;
    if (!platform::exists(file)) {
        animation::Graph g;
        g.name = stem + "@" + clip;
        animation::Layer base;
        base.name = "Base Layer";
        animation::Machine root;
        root.name = base.name;
        root.path = base.name;
        root.states.push_back(0);
        root.default_state = 0;
        base.machines.push_back(std::move(root));
        animation::State st;
        st.name = clip;
        st.path = base.name + "." + clip;
        st.motion = 0;
        base.states.push_back(std::move(st));
        g.layers.push_back(std::move(base));
        animation::Motion motion;
        motion.name = clip;
        motion.clip = clip_id;
        g.motions.push_back(std::move(motion));
        const std::string text = core::json::write(animation::graph_to_json(g)) + "\n";
        if (pending_text != nullptr) { *pending_text = text; return true; }
        GuardedOptions opts;
        opts.passing = false;
        opts.allow_play = true;
        if (!write_guarded_file(s, "Create Animation Graph " + graph_path, "assets/" + graph_path, text, std::nullopt, error, opts)) {
            error = "cannot write " + graph_path + ": " + error;
            return false;
        }
        if (!take_in(s, {graph_path}, error)) return false;
    }
    const auto gr = db.find_path(graph_path);
    if (gr == nullptr) { error = graph_path + " is not in the asset database; rescan the assets"; return false; }
    graph_id = gr->id.str();
    return true;
}

struct Placement {
    const assets::Model* model = nullptr;
    const assets::AssetRecord* record = nullptr;
    std::uint32_t first_id = 0;
    std::vector<std::uint32_t> node_ids;  // the local id each node gets
};
Value node_entity(const Placement& p, int index, std::vector<std::string>& warnings) {
    const assets::NodeData& n = p.model->nodes[static_cast<std::size_t>(index)];
    Object o;
    o.emplace_back("id", Value(scene::LocalId{p.node_ids[static_cast<std::size_t>(index)]}.str()));
    o.emplace_back("name", Value(n.name.empty() ? "Node " + std::to_string(index) : n.name));
    Object comps;
    comps.emplace_back("Transform", transform(n.translation, n.rotation, n.scale));
    if (n.mesh >= 0 && static_cast<std::size_t>(n.mesh) < p.model->meshes.size()) {
        const assets::MeshData& md = p.model->meshes[static_cast<std::size_t>(n.mesh)];
        const std::string mesh = sub_id(*p.record, "mesh:" + md.name);
        if (mesh.empty() || md.primitives.empty()) warnings.push_back("node " + n.name + ": mesh " + md.name + " has no sub-asset and is left out");
        else {
            Object mr;
            mr.emplace_back("mesh", Value(mesh));
            Array materials;
            for (const assets::MeshPrimitive& prim : md.primitives) {
                const std::string mat = prim.material >= 0 && static_cast<std::size_t>(prim.material) < p.model->materials.size() ? sub_id(*p.record, "material:" + p.model->materials[static_cast<std::size_t>(prim.material)].name) : std::string();
                materials.emplace_back(mat);
            }
            mr.emplace_back("material", materials.front());
            if (materials.size() > 1) mr.emplace_back("materials", Value(std::move(materials)));
            comps.emplace_back("MeshRenderer", Value(std::move(mr)));
            if (n.skin >= 0 && static_cast<std::size_t>(n.skin) < p.model->skins.size()) {
                const assets::SkinData& sd = p.model->skins[static_cast<std::size_t>(n.skin)];
                Object sm;
                Array bones;
                for (const int j : sd.joints) bones.emplace_back(j >= 0 && static_cast<std::size_t>(j) < p.node_ids.size() ? scene::LocalId{p.node_ids[static_cast<std::size_t>(j)]}.str() : std::string());
                if (sd.skeleton_root >= 0 && static_cast<std::size_t>(sd.skeleton_root) < p.node_ids.size()) sm.emplace_back("root_bone", Value(scene::LocalId{p.node_ids[static_cast<std::size_t>(sd.skeleton_root)]}.str()));
                sm.emplace_back("bones", Value(std::move(bones)));
                comps.emplace_back("SkinnedMesh", Value(std::move(sm)));
            }
        }
    }
    o.emplace_back("components", Value(std::move(comps)));
    Array children;
    for (const int c : n.children) if (c >= 0 && static_cast<std::size_t>(c) < p.model->nodes.size()) children.emplace_back(node_entity(p, c, warnings));
    o.emplace_back("children", Value(std::move(children)));
    return Value(std::move(o));
}

}  // namespace

bool read_imported_model(const assets::AssetRecord& r, assets::Model& m, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (r.in_flight) { error = r.path + " is still importing; place it when the Project window shows it imported"; return false; }
    if (!r.imported || r.intermediate_files.empty()) { error = r.path + " did not import" + (r.error.empty() ? std::string() : ": " + r.error) + "; fix the file or its import settings and rescan"; return false; }
    if (!platform::read_file(platform::join(r.intermediate_dir, r.intermediate_files[0]), bytes) || !assets::deserialize_model(bytes, m)) { error = "the import of " + r.path + " is unreadable; rescan the assets to import it again"; return false; }
    return true;
}

Value model_tree(const assets::AssetRecord& record, const assets::Model& model, std::span<const std::uint32_t> ids, const std::string& name, std::vector<std::string>& warnings) {
    Placement p;
    p.model = &model;
    p.record = &record;
    p.first_id = ids.front();
    p.node_ids.assign(ids.begin() + 1, ids.end());
    Array children;
    for (const int root : model.roots) if (root >= 0 && static_cast<std::size_t>(root) < model.nodes.size()) children.emplace_back(node_entity(p, root, warnings));
    return Value(Object{{"id", Value(scene::LocalId{ids.front()}.str())}, {"name", Value(name)}, {"children", Value(std::move(children))}});
}

namespace {
constexpr CommandParam kPlace[] = {
    {"path", "string", "the model below the assets folder (default: the model selected in the Project window)", false},
    {"name", "string", "the root entity's name (default: the file name without its extension)", false},
    {"parent", "string", "parent local id ('primary' for the selection's primary; default: a root of the scene)", false},
    {"position", "array", "the root's position [x, y, z] in metres in its parent's frame (default [0, 0, 0])", false},
    {"clip", "string", "the clip the root's Animator plays (default: the model's first clip)", false},
    {"animator", "bool", "an Animator on the root when the model has clips (default true)", false},
    {"id", "string", "the root's local id (a replay passes the logged one, with stable and children)", false},
    {"stable", "string", "the root's stable id, 16 hex digits (a replay passes the logged one)", false},
    {"children", "array", "the subtree the first run placed (a replay passes the logged one)", false}};

// A placement beside the frames, a client's or an import's last step: the model is read by a job and a new graph is scanned in before the command runs again with both.
struct PlaceBeside final : CommandState {
    std::shared_ptr<const platform::ResolvedRoot> project;
    std::string path, folder;  // the asset and its import
    std::shared_ptr<const assets::Model> model;
};
// `ready` once, then the command again; a second wait of that run goes on in the same answer.
CommandResult again_when(Session& s, std::string name, Value params, std::function<bool(Session&, std::string& error)> ready) {
    struct Chain { std::function<bool(Session&, std::string&)> ready; LaterAnswer next; };
    const auto chain = std::make_shared<Chain>(Chain{std::move(ready), {}});
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(true)}}));
    r.later = [chain, name = std::move(name), params = std::move(params), project = s.resolved_root()](Session& to, CommandResult& out) {
        if (chain->next) return chain->next(to, out);
        if (to.resolved_root() != project) { out = CommandResult::fail(name + ": the project was closed"); return true; }
        std::string error;
        if (!chain->ready(to, error)) return false;
        if (!error.empty()) { out = CommandResult::fail(error); return true; }
        CommandResult ran = to.run(name, params);
        if (!ran.later) { out = std::move(ran); return true; }
        chain->next = std::move(ran.later);
        return false;
    };
    return r;
}
// Reads the model on a job; true when `out` answers (later, or with the refusal).
bool read_beside(Session& s, const CommandArgs& a, const assets::AssetRecord& r, CommandResult& out) {
    struct Read { core::Work work; assets::AssetRecord record; assets::Model model; std::string error; std::atomic<bool> ended{false}; };
    const auto read = std::make_shared<Read>(core::Work("Place " + std::string(platform::file_name(r.path))));
    read->record = r;
    jobs::JobDesc job;
    job.name = "model-place";
    job.subsystem = "editor";
    job.background = true;
    job.fn = [read] { (void)read_imported_model(read->record, read->model, read->error); read->ended.store(true, std::memory_order_release); };
    jobs::run(std::move(job));
    Value params = a.params.type() == Type::Object ? a.params : Value(Object{});
    params.set("path", Value(r.path));
    out = again_when(s, "model.place", std::move(params), [read](Session& to, std::string& error) {
        if (!read->ended.load(std::memory_order_acquire)) return false;
        error = read->error;
        if (!error.empty()) return true;
        auto state = std::make_unique<PlaceBeside>();
        state->project = to.resolved_root();
        state->path = read->record.path;
        state->folder = read->record.intermediate_dir;
        state->model = std::shared_ptr<const assets::Model>(read, &read->model);
        to.command_state("model.place") = std::move(state);
        return true;
    });
    return true;
}

CommandResult model_place(Session& s, const CommandArgs& a) {
    assets::Database* db = s.assets();
    if (db == nullptr) return CommandResult::fail("no asset database: open a project first");
    if (s.saves_beside() && !s.answers_later()) {
        // a person's: the model is read and its graph written beside the frames, as for a client
        CommandArgs given = a;
        if (given.params.type() != Type::Object) given.params = Value(Object{});
        if (a.str("path").empty()) given.params.set("path", Value(s.asset_selection));
        return in_steps(s, a, [part = std::make_shared<CommandPart>(), given](Session& to) { return part->run(to, "model.place", given.params); });
    }
    const auto hold = s.asset_lock();
    const std::string path = a.str("path", s.asset_selection);
    if (path.empty()) return CommandResult::fail("no model: pass path=<model below assets/> or select a model in the Project window");
    auto r = db->find_path(path);
    if (r == nullptr) return CommandResult::fail("no asset at " + path + " (the path is relative to the assets folder; rescan if the file is new)");
    if (!r->imported || r->missing_intermediates || (core::on_frame_thread() && r->kind == assets::Kind::Model)) {
        assets::detail::ImportWait imports;
        const assets::detail::ImportWait::Watch watch(imports);
        assets::AssetRecord now;
        if (db->ensure_imported_path(path, now)) r = std::make_shared<const assets::AssetRecord>(std::move(now));
        else if (imports.requested()) {
            CommandArgs again = a;
            if (again.params.type() != Type::Object) again.params = Value(Object{});
            again.params.set("path", Value(path));
            return after_import(s, again, imports);
        } else return CommandResult::fail(path + ": " + (now.error.empty() ? "the model did not import" : now.error));
    }
    if (r->kind != assets::Kind::Model) return CommandResult::fail(path + " is a " + std::string(assets::kind_name(r->kind)) + " asset, not a model");
    std::string error;
    const bool beside = s.answers_later() && a.get("children") == nullptr;
    std::shared_ptr<const assets::Model> model;
    if (std::unique_ptr<CommandState>& slot = s.command_state("model.place"); beside && slot != nullptr)
        if (const auto* state = static_cast<const PlaceBeside*>(slot.get()); state->project == s.resolved_root() && state->path == path && state->folder == r->intermediate_dir) model = state->model;
    if (beside && model == nullptr && r->imported && !r->in_flight) {
        CommandResult out;
        if (read_beside(s, a, *r, out)) return out;
    }
    s.command_state("model.place").reset();
    if (model == nullptr) {
        auto loaded = std::make_shared<assets::Model>();
        if (!read_imported_model(*r, *loaded, error)) return CommandResult::fail(error);
        model = std::move(loaded);
    }
    const assets::Model& m = *model;
    if (m.roots.empty()) return CommandResult::fail(path + " has no nodes to place");
    Value position = triple(0, 0, 0);
    if (const Value* pos = a.get("position")) {
        if (pos->type() != Type::Array || pos->as_array().size() != 3 || !std::all_of(pos->as_array().begin(), pos->as_array().end(), [](const Value& v) { return v.is_number() && std::isfinite(v.as_double()); })) return CommandResult::fail("position is [x, y, z] in metres");
        position = *pos;
    }
    const scene::Document& doc = *s.active()->doc;
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : (a.str("parent") == "primary" ? s.primary() : scene::LocalId::parse(a.str("parent")));
    if (!a.str("parent").empty() && doc.find(parent) == nullptr) return CommandResult::fail("no parent " + a.str("parent") + " in the scene");
    // the Animator: a graph playing the chosen clip
    std::string clip, graph_path, graph_id;
    if (!m.clips.empty() && a.flag("animator", true)) {
        clip = a.str("clip", m.clips.front().name);
        if (std::none_of(m.clips.begin(), m.clips.end(), [&](const assets::ClipData& c) { return c.name == clip; })) {
            std::string names;
            for (const assets::ClipData& c : m.clips) names += (names.empty() ? "" : ", ") + c.name;
            return CommandResult::fail(path + " has no clip " + clip + "; its clips: " + names);
        }
        std::string pending_graph;
        if (!clip_graph(s, *db, *r, clip, graph_path, graph_id, error, (beside || core::on_frame_thread()) ? &pending_graph : nullptr)) return CommandResult::fail(error);
        if (!pending_graph.empty()) {
            FileTransactionHost host = s.file_host();
            if (host.root == nullptr || s.project() == nullptr) return CommandResult::fail("no project is open");
            host.refusal = [drives = s.project()->drives()]() -> std::string { std::string away; (void)drives.there(away); return away; };
            struct WriteGraph { core::Work work; FileTransactionHost host; std::string path, text, error; std::atomic<bool> ended{false}; CommandResult look; bool started_look = false; };
            auto wg = std::make_shared<WriteGraph>(core::Work("Create Animation Graph " + graph_path), std::move(host), graph_path, std::move(pending_graph));
            jobs::JobDesc job;
            job.name = "model-clip-graph";
            job.subsystem = "editor";
            job.background = true;
            job.fn = [wg] {
                FilePlan plan("Create Animation Graph " + wg->path);
                plan.passing = false;
                plan.write("assets/" + wg->path, wg->text, std::nullopt);
                FileResult files;
                if (FileTransaction::apply(wg->host, std::move(plan), files) == nullptr) wg->error = "cannot write " + wg->path + ": " + files.text();
                wg->ended.store(true, std::memory_order_release);
            };
            Value params = a.params.type() == Type::Object ? a.params : Value(Object{});
            params.set("path", Value(path));
            if (core::on_frame_thread() && (!beside || !s.in_window() || !jobs::started())) {
                assets::detail::ImportWait imports;
                auto graph = std::make_shared<assets::detail::ImportWait::Flight>();
                imports.sources.push_back(graph);
                if (!assets::Database::read_in_background(db, [db, wg, graph, write = std::move(job.fn)] {
                        write();
                        if (wg->error.empty()) {
                            db->scan_of({wg->path});
                            if (!db->save()) wg->error = "cannot save the index of " + wg->path;
                        }
                        if (!wg->error.empty()) core::emit(core::Severity::Error, "editor", wg->error);
                        graph->finish(std::move(wg->error));
                    })) return CommandResult::fail("cannot start the graph reader");
                return after_import(s, CommandArgs{std::move(params), a.command}, imports);
            }
            jobs::run(std::move(job));
            return again_when(s, "model.place", std::move(params), [wg](Session& to, std::string& err) {
                if (!wg->ended.load(std::memory_order_acquire)) return false;
                if (!wg->error.empty()) { err = wg->error; return true; }
                if (!wg->started_look) {
                    wg->started_look = true;
                    wg->look = import_again(to, {wg->path}, CommandResult::success(), {});
                    if (!wg->look.ok) { err = wg->look.error; return true; }
                }
                if (!wg->look.later) return true;
                CommandResult ended;
                if (!wg->look.later(to, ended)) return false;
                if (!ended.ok) err = ended.error;
                return true;
            });
        }
        r = db->find_path(path);  // the scan that found the new graph may have moved the records
        if (r == nullptr) return CommandResult::fail(path + " left the asset database during the placement");
    } else if (!a.str("clip").empty()) return CommandResult::fail(m.clips.empty() ? path + " has no clips" : "clip and animator=false exclude each other");
    std::string stem(platform::file_name(path));
    stem = stem.substr(0, stem.rfind('.'));
    Value payload;
    if (const Value* recorded = a.get("children"); recorded != nullptr && !a.str("id").empty()) {
        // a replay: the subtree the first run produced, with its ids and stable ids
        payload = Value(Object{});
        payload.set("id", Value(a.str("id")));
        payload.set("stable", Value(a.str("stable")));
        payload.set("name", Value(a.str("name", stem)));
        payload.set("children", *recorded);
    } else {
        std::vector<std::string> warnings;
        std::vector<std::uint32_t> ids{doc.next_id().value};
        for (std::size_t i = 0; i < m.nodes.size(); ++i) ids.push_back(doc.free_id(scene::LocalId{ids.back()}).value);
        payload = model_tree(*r, m, ids, a.str("name", stem), warnings);
        for (const std::string& w : warnings) s.log(core::Severity::Warning, "editor", "model.place " + path + ": " + w);
    }
    Object comps;
    comps.emplace_back("Transform", Value(Object{{"position", position}, {"rotation", Value(Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)})}, {"scale", triple(1, 1, 1)}}));
    if (!graph_id.empty()) comps.emplace_back("Animator", Value(Object{{"graph", Value(graph_id)}}));
    payload.set("components", Value(std::move(comps)));
    if (std::string why; wants_whole_impostor(*db, *r) && !give_whole_impostor(*r, m, payload, why)) s.log(core::Severity::Warning, "editor", "model.place " + path + ": no impostor for the tree: " + why);
    scene::Command c = scene::cmd_create(a.str("name", stem), parent);
    c.payload = payload;
    scene::Result res = s.apply(c);
    if (!res.ok) return CommandResult::fail(res.reason);
    const scene::LocalId first = res.resolved.target.valid() ? res.resolved.target : res.created;
    res.created = s.select_created(first);
    const scene::Document& home = *s.active()->doc;
    Object out;
    out.emplace_back("created", Value(res.created.str()));
    out.emplace_back("model", Value(path));
    std::int64_t created = 0;
    const auto count = [&](const auto& self, scene::LocalId id) -> void { ++created; if (const scene::Entity* e = home.find(id)) for (const scene::LocalId c : e->children) self(self, c); };
    count(count, res.created);
    out.emplace_back("entities", Value(created));
    if (!clip.empty()) { out.emplace_back("clip", Value(clip)); out.emplace_back("graph", Value(graph_path)); out.emplace_back("graph_id", Value(graph_id)); }
    out.emplace_back("edits", Value(static_cast<std::int64_t>(s.edit_count())));
    CommandResult result = CommandResult::success(Value(std::move(out)));
    // the log records the subtree with its ids so a replay reproduces the files
    Object resolved = a.params.type() == Type::Object ? a.params.as_object() : Object{};
    std::erase_if(resolved, [](const auto& kv) { return kv.first == "id" || kv.first == "stable" || kv.first == "children" || kv.first == "path"; });
    const Value full = s.entity_as_made(home, res.created);
    resolved.emplace_back("path", Value(path));
    resolved.emplace_back("id", Value(first.str()));
    if (const Value* st = full.find("stable")) resolved.emplace_back("stable", *st);
    if (const Value* kids = full.find("children")) resolved.emplace_back("children", *kids);
    result.resolved = Value(std::move(resolved));
    return result;
}

std::string uri_decoded(std::string_view uri) {
    std::string out;
    for (std::size_t i = 0; i < uri.size(); ++i) {
        const auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        if (uri[i] == '%' && i + 2 < uri.size() && hex(uri[i + 1]) >= 0 && hex(uri[i + 2]) >= 0) { out.push_back(static_cast<char>(hex(uri[i + 1]) * 16 + hex(uri[i + 2]))); i += 2; }
        else out.push_back(uri[i]);
    }
    return out;
}
bool lower_ends(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    for (std::size_t i = 0; i < suffix.size(); ++i) if (static_cast<char>(std::tolower(static_cast<unsigned char>(s[s.size() - suffix.size() + i]))) != suffix[i]) return false;
    return true;
}
// a relative reference that stays in the model's folder: no root, no drive, no ".." step
bool stays_below(std::string_view ref) {
    if (ref.empty() || ref.front() == '/' || ref.front() == '\\' || ref.find(':') != std::string_view::npos) return false;
    std::size_t start = 0;
    while (start <= ref.size()) {
        std::size_t end = ref.find_first_of("/\\", start);
        if (end == std::string_view::npos) end = ref.size();
        if (ref.substr(start, end - start) == "..") return false;
        start = end + 1;
    }
    return true;
}
// the files a model file reads beside itself: the buffers and images of a .gltf or .glb, an FBX's textures
std::vector<std::string> model_references(const std::string& file, const std::vector<std::uint8_t>& bytes) {
    std::vector<std::string> refs;
    if (lower_ends(file, ".gltf") || lower_ends(file, ".glb")) {
        Value doc;
        core::json::ParseError pe;
        std::string_view text;
        std::string error;
        if (!assets::gltf_json(bytes, text, error) || !core::json::parse(text, doc, pe)) return refs;
        for (const char* list : {"buffers", "images"})
            if (const Value* l = doc.find(list); l != nullptr && l->type() == Type::Array)
                for (const Value& item : l->as_array())
                    if (const Value* uri = item.find("uri"); uri != nullptr && uri->type() == Type::String && !uri->as_string().starts_with("data:"))
                        if (std::string ref = uri_decoded(uri->as_string()); std::find(refs.begin(), refs.end(), ref) == refs.end()) refs.push_back(std::move(ref));
    } else if (lower_ends(file, ".fbx")) {
        assets::Model m;
        std::string error;
        if (assets::load_fbx(bytes, m, error))
            for (const std::string& image : m.images) if (!image.starts_with("embedded:")) refs.push_back(image);
    } else if (assets::is_obj_path(file)) {
        // its material libraries, then each texture as the library names it
        assets::Model m;
        std::string error;
        if (assets::load_obj(bytes, platform::parent_path(file), m, error)) {
            refs = m.external_files;
            for (std::size_t i = 0; i < m.images.size(); ++i) refs.push_back(i < m.image_names.size() && m.image_names[i].size() > 1 ? m.image_names[i].back() : m.images[i]);
        }
    }
    return refs;
}
// the files an importer reads beside a model: images, a glTF's binary buffers and an OBJ's material libraries
bool copyable_reference(std::string_view ref) {
    for (const char* ext : {".png", ".jpg", ".jpeg", ".tga", ".bmp", ".tif", ".tiff", ".exr", ".hdr", ".psd", ".webp", ".dds", ".ktx2", ".bin", ".mtl"})
        if (lower_ends(ref, ext)) return true;
    return false;
}

constexpr CommandParam kImport[] = {
    {"file", "string", "the model file on disk (.fbx, .glb, .gltf, .obj); the Asset Browser's Import Model picks it", true},
    {"folder", "string", "the folder below assets/ the model's own folder goes into, '.' for assets/ itself (default models)", false},
    {"place", "bool", "place the imported model in the active scene with model.place (default true when a scene is open)", false},
    {"position", "array", "where model.place puts the model [x, y, z] in metres (default [0, 0, 0])", false},
    {"overwrite", "bool", "replace files of the model's folder that hold other content (default false: refused with the files in clash; the Asset Browser asks)", false},
    {"rename", "bool", "import into the next free numbered folder (<name> 2, ...) when the model's folder holds other content (default false)", false}};

// On any thread: `said` are the warnings for the caller to log.
bool plan_import(const std::shared_ptr<const platform::ResolvedRoot>& root, const std::string& file, const std::string& folder, OnClash on_clash, std::set<std::string>& taken, FilePlan& plan, ModelImport& out, std::vector<std::string>& said, std::string& error) {
    if (root == nullptr) { error = "no project is open"; return false; }
    if (!lower_ends(file, ".fbx") && !lower_ends(file, ".glb") && !lower_ends(file, ".gltf") && !assets::is_obj_path(file)) { error = file + " is no FBX, glTF or OBJ model (.fbx, .glb, .gltf, .obj)"; return false; }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) { error = "cannot read " + file; return false; }
    if (!stays_below(folder)) { error = "folder is a folder below assets/, without '..': " + folder; return false; }
    const std::string parent = folder == "." ? std::string() : folder + "/", name(platform::file_name(file)), stem = name.substr(0, name.rfind('.')), source_dir(platform::parent_path(file));
    // what the model reads beside itself, only from its own folder tree: a reference with a root, a drive or a '..' step is never read
    struct Part { std::string dest, source; core::ContentHash hash; };
    std::vector<Part> parts{{name, file, core::content_hash(std::span<const std::uint8_t>(bytes))}};
    ListedNames listed;
    for (std::string ref : model_references(file, bytes)) {
        std::replace(ref.begin(), ref.end(), '\\', '/');
        if (!stays_below(ref) || !copyable_reference(ref)) {
            out.refused.emplace_back(Value(ref));
            said.push_back("model.import " + name + ": its reference " + ref + (stays_below(ref) ? " is no image or buffer" : " leaves the model's folder") + "; not copied");
            continue;
        }
        std::string beside = ref;
        std::vector<std::uint8_t> data;
        if (!platform::read_file(platform::join(source_dir, beside), data) && !platform::read_file(platform::join(source_dir, beside = std::string(platform::file_name(ref))), data)) {
            out.missing.emplace_back(Value(ref));
            said.push_back("model.import " + name + ": its file " + ref + " is not beside it; copy it beside the imported model");
            continue;
        }
        const std::string source = platform::join(source_dir, listed.as_listed(source_dir, beside));
        out.sources.push_back(platform::normalize(source));
        if (std::none_of(parts.begin(), parts.end(), [&](const Part& p) { return p.dest == ref; })) parts.push_back({ref, source, core::content_hash(std::span<const std::uint8_t>(data))});
    }
    // a folder whose files hold other content is replaced, numbered or kept: never written over without asking
    const auto lower = [](std::string t) { for (char& c : t) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32); return t; };
    std::string full, assets_full;
    if (!root->inside("assets", assets_full, error)) return false;
    // a name a folder lists in other letter case is that file or folder, as on a volume that folds case
    const auto as_listed = [&](const std::string& path) { return listed.as_listed(assets_full, path); };
    const auto hash_of = [&](const std::string& path, core::ContentHash& h) { std::vector<std::uint8_t> now; if (!platform::read_file(path, now)) return false; h = core::content_hash(std::span<const std::uint8_t>(now)); return true; };
    const auto clashes = [&](const std::string& dir) {
        out.clash.clear();
        for (const Part& p : parts) {
            const std::string dest = as_listed(dir + "/" + p.dest);
            if (!root->inside("assets/" + dest, full, error)) return false;
            core::ContentHash h;
            if (taken.contains(lower(dest)) || (platform::exists(full) && (!hash_of(full, h) || h != p.hash))) out.clash.push_back(dest);
        }
        return true;
    };
    std::string dir = parent + stem;
    if (!clashes(dir)) return false;
    if (!out.clash.empty() && on_clash == OnClash::Refuse) { out.target = as_listed(dir + "/" + name); return true; }
    for (int n = 2; !out.clash.empty() && on_clash == OnClash::Number; ++n) {
        if (n == 1000) { error = "assets/" + folder + " already holds 999 models named " + stem; return false; }
        dir = parent + stem + " " + std::to_string(n);
        if (!clashes(dir)) return false;
    }
    out.clash.clear();
    for (const Part& p : parts) {
        const std::string dest = as_listed(dir + "/" + p.dest);
        if (!root->inside("assets/" + dest, full, error)) return false;
        taken.insert(lower(dest));
        std::optional<core::ContentHash> now;
        if (platform::exists(full)) { core::ContentHash h; if (!hash_of(full, h)) { error = "cannot read assets/" + dest; return false; } if (h == p.hash) continue; now = h; }
        plan.copy(p.source, "assets/" + dest, now);
        out.copied.emplace_back(Value(dest));
    }
    out.target = as_listed(dir + "/" + name);
    return true;
}

CommandResult clash_refusal(const ModelImport& model) {
    std::string list;
    Array names;
    for (const std::string& c : model.clash) { list += "\n  assets/" + c; names.emplace_back(Value("assets/" + c)); }
    CommandResult r = CommandResult::fail("the model's folder holds other content in" + list + "\npass overwrite=true to replace it or rename=true to import into a numbered folder");
    r.value = Value(Object{{"clash", Value(std::move(names))}});
    return r;
}

// An import beside the frames: plan, copies, imports and placement one after the other, the frames between them the person's.
struct ImportBeside : std::enable_shared_from_this<ImportBeside> {
    core::Work work;
    std::string file, folder;
    std::string scene, selected;  // the active one and the selected asset when it was asked for; empty: it places nothing
    OnClash on_clash = OnClash::Refuse;
    bool client = false;
    std::optional<Value> position;
    std::shared_ptr<const platform::ResolvedRoot> project;
    FilePlan plan;
    ModelImport model;
    std::vector<std::string> said;
    std::string error;
    std::atomic<bool> planned{false};
    bool copying = false, copied = false, scanning = false, scanned = false, placing = false;
    std::vector<std::string> brought;  // the copies below assets/: only they are looked at and waited for
    std::optional<std::size_t> mark;  // the history before the copies' step
    CommandResult placed;

    explicit ImportBeside(const std::string& what) : work(what), plan(what) {}
    bool step(Session& s, CommandResult& out);
    bool end(Session& s, CommandResult& out);
    [[nodiscard]] bool away(Session& s) const;  // its scene is not the active one any more
};

bool ImportBeside::step(Session& s, CommandResult& out) {
    if (s.resolved_root() != project) { out = CommandResult::fail("model.import: the project was closed"); return true; }
    if (!planned.load(std::memory_order_acquire)) return false;
    if (!copying) {
        for (const std::string& line : std::exchange(said, {})) s.log(core::Severity::Warning, "editor", line);
        if (!error.empty()) { out = CommandResult::fail(error); return true; }
        if (!model.clash.empty()) { out = clash_refusal(model); return true; }
        if (!s.files_running().empty()) return false;  // another step's files first
        copying = true;
        if (model.copied.empty()) copied = true;
        else {
            mark = s.undo_mark();
            brought = plan.touched("assets/");
            plan.with(scanned_state(s, plan));
            plan.beside = true;
            const Session::FilesDone ended = [self = shared_from_this()](Session&, const scene::Result& r, const FileResult&) { self->copied = true; if (!r.ok) self->error = r.reason; };
            if (client) s.run_client_files(std::move(plan), ended); else s.run_files(std::move(plan), std::nullopt, ended);
        }
    }
    if (!copied) return false;
    if (!error.empty()) { out = CommandResult::fail(error); return true; }
    if (!scanning) {
        scanning = true;
        if (!brought.empty()) scanned = true;  // the copies' step looked at them
        else s.scan_beside([self = shared_from_this()](Session&, const Session::AssetScan& r) { self->scanned = true; self->error = r.error; });
    }
    if (!scanned) return false;
    if (!error.empty()) { out = CommandResult::fail("asset.scan: " + error); return true; }
    if (importing(s, brought)) return false;
    if (!placing) {
        placing = true;
        if (s.asset_selection == selected) s.asset_selection = model.target;
        if (scene.empty()) return end(s, out);
        if (away(s)) return end(s, out);
        // one step with the copies only when nobody edited in between
        if (mark && s.undo_mark() != *mark + 1) mark.reset();
        Object params{{"path", Value(model.target)}};
        if (position) params.emplace_back("position", *position);
        placed = s.run("model.place", Value(std::move(params)));
    }
    if (placed.later) {
        if (away(s)) { placed = {}; return end(s, out); }
        const auto later = placed.later;
        CommandResult r;
        const std::size_t before = s.undo_mark();
        if (!later(s, r)) return false;
        if (mark && before != *mark + 1) mark.reset();
        placed = std::move(r);
        placed.later = nullptr;
    }
    if (!placed.ok) { out = CommandResult::fail("the model is in assets/" + model.target + "; model.place: " + placed.error); return true; }
    if (mark && s.undo_mark() == *mark + 2) s.join_undo(*mark);
    return end(s, out);
}

bool ImportBeside::away(Session& s) const { return s.active() == nullptr || s.active()->name != scene; }

bool ImportBeside::end(Session& s, CommandResult& out) {
    Object o;
    o.emplace_back("path", Value(model.target));
    o.emplace_back("copied", Value(std::move(model.copied)));
    o.emplace_back("missing", Value(std::move(model.missing)));
    o.emplace_back("refused", Value(std::move(model.refused)));
    if (placed.value.type() == Type::Object) o.emplace_back("placed", placed.value);
    else if (!scene.empty()) {
        o.emplace_back("not_placed", Value("the scene " + scene + " is not the active one any more; model.place path=" + model.target + " places it"));
        s.log(core::Severity::Info, "editor", "Import Model: the model is in assets/" + model.target + "; it is not placed, because " + scene + " is not the active scene any more");
    }
    out = CommandResult::success(Value(std::move(o)));
    return true;
}

CommandResult model_import(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr || s.resolved_root() == nullptr) return CommandResult::fail("no asset database: open a project first");
    const bool overwrite = a.flag("overwrite"), rename = a.flag("rename");
    if (overwrite && rename) return CommandResult::fail("overwrite and rename exclude each other");
    const std::string given = a.str("file");
    if (given.empty()) return CommandResult::fail("pass file=<path of an .fbx, .glb, .gltf or .obj file>");
    std::string file, error;
    if (!caller_path(s, "file", given, Reach::Read, file, error)) return CommandResult::fail(error);
    const bool window = (s.beside_frame() && s.rescans_beside() && !s.answers_now()) || (core::on_frame_thread() && !s.client_beside());
    if (s.client_beside() || window) {
        const auto run = std::make_shared<ImportBeside>("Import " + std::string(platform::file_name(file)));
        run->file = file;
        run->folder = a.str("folder", "models");
        run->on_clash = overwrite ? OnClash::Replace : rename ? OnClash::Number : OnClash::Refuse;
        run->client = !window || !s.beside_frame();
        run->selected = s.asset_selection;
        if (s.active() != nullptr && a.flag("place", true)) run->scene = s.active()->name;
        if (const Value* pos = a.get("position")) run->position = *pos;
        run->project = s.resolved_root();
        jobs::JobDesc job;
        job.name = "model-import";
        job.subsystem = "editor";
        job.background = true;
        job.fn = [run] {
            std::set<std::string> taken;
            if (!plan_import(run->project, run->file, run->folder, run->on_clash, taken, run->plan, run->model, run->said, run->error) && run->error.empty()) run->error = "cannot plan the import";
            run->planned.store(true, std::memory_order_release);
        };
        jobs::run(std::move(job));
        CommandResult r = CommandResult::success(Value(Object{{"running", Value(true)}}));
        if (!window) { r.later = [run](Session& to, CommandResult& out) { const Session::Beside beside(to); return run->step(to, out); }; return r; }
        // a person's goes on whether anybody waits for its answer or not
        const auto answer = std::make_shared<std::optional<CommandResult>>();
        s.until([run, answer](Session& to, bool closing) {
            const Session::Beside beside(to);
            CommandResult out = CommandResult::fail("model.import: the project was closed");
            if (!closing && !run->step(to, out)) return false;
            if (!out.ok) to.log(core::Severity::Warning, "editor", "model.import: " + out.error.substr(0, out.error.find('\n')));
            *answer = std::move(out);
            return true;
        });
        r.later = [answer](Session&, CommandResult& out) { if (answer->has_value()) out = **answer; return answer->has_value(); };
        return r;
    }
    FilePlan plan("Import " + std::string(platform::file_name(file)));
    ModelImport model;
    std::set<std::string> taken;
    std::vector<std::string> said;
    const bool planned = plan_import(s.resolved_root(), file, a.str("folder", "models"), overwrite ? OnClash::Replace : rename ? OnClash::Number : OnClash::Refuse, taken, plan, model, said, error);
    for (const std::string& line : said) s.log(core::Severity::Warning, "editor", line);
    if (!planned) return CommandResult::fail(error);
    if (!model.clash.empty()) return clash_refusal(model);
    const std::size_t mark = s.undo_mark();
    if (!model.copied.empty()) {
        FileResult files;
        plan.with(scanned_state(s, plan));
        if (const scene::Result r = s.apply_files(plan, files); !r.ok) return CommandResult::fail(r.reason);
    }
    const std::string target = model.target;
    CommandResult scanned;
    {
        const Session::AtOnce at_once(s);  // the model is placed from it next
        scanned = s.run("asset.scan");
    }
    if (!scanned.ok) return CommandResult::fail("asset.scan: " + scanned.error);
    s.asset_selection = target;
    Object out;
    out.emplace_back("path", Value(target));
    out.emplace_back("copied", Value(std::move(model.copied)));
    out.emplace_back("missing", Value(std::move(model.missing)));
    out.emplace_back("refused", Value(std::move(model.refused)));
    if (s.active() != nullptr && a.flag("place", true)) {
        Object place{{"path", Value(target)}};
        if (const Value* pos = a.get("position")) place.emplace_back("position", *pos);
        const CommandResult placed = s.run("model.place", Value(std::move(place)));
        if (!placed.ok) return CommandResult::fail("the model is in assets/" + target + "; model.place: " + placed.error);
        s.join_undo(mark);
        out.emplace_back("placed", placed.value);
    }
    return CommandResult::success(Value(std::move(out)));
}
}  // namespace
void link_model_editor_commands() noexcept {}

bool plan_model_import(Session& s, const std::string& file, const std::string& folder, OnClash on_clash, std::set<std::string>& taken, FilePlan& plan, ModelImport& out,
                       std::vector<std::string>& warnings, std::string& error) {
    return plan_import(s.resolved_root(), file, folder, on_clash, taken, plan, out, warnings, error);
}
}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("model.place", "Place Model", "Entity", "", "places an imported model in the active scene as its node tree: an entity per node with its transform, a MeshRenderer with the model's materials, a SkinnedMesh bound to the node entities, and an Animator playing a clip; one undo step", kPlace, &model_place, true, true, true, None);
JAGE_EDITOR_COMMAND("model.import", "Import Model...", "Asset", "", "copies a model file (FBX, glTF, OBJ; a native file picker when no file is given) with the images, buffers and material libraries it names below its own folder into assets/<folder>/<name>/ (other content there is replaced or renamed only when asked), scans it in and places it in the active scene with model.place", kImport, &model_import, true, false, false, None);
