// Shader graph editor commands (shadergraph.*) and the Shader Graph panel; every panel action is one command.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <utility>

#include "jage/editor/asset_index.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/graph_canvas.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shaders/shared_cache.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/choices.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace sg = shadergraph;

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
std::string assets_dir(Session& s) {
    if (assets::Database* db = s.assets()) return std::string(db->assets_dir());
    return platform::join(s.project_folder(), "assets");
}
// a graph below assets/ as assets_path checks it; empty when refused
std::string graph_file(Session& s, const std::string& path) { std::string full, error; return assets_path(s, "path", path, full, error) ? full : std::string(); }
bool graph_path_ok(Session& s, const std::string& path) { return !path.empty() && path.ends_with(".shadergraph.json") && !graph_file(s, path).empty(); }

std::string graph_file_checked(Session& s, const std::string& path, std::string& error) {
    if (!graph_path_ok(s, path)) { error = "path must name a .shadergraph.json below the assets folder"; return {}; }
    std::string file = s.assets() ? s.assets()->checked_file(path) : std::string{};
    if (file.empty()) error = "Cannot read " + path;
    return file;
}
bool read_graph(const std::string& file, const std::string& path, sg::Graph& g, std::string& error, core::ContentHash* hash = nullptr) {
    std::string raw;
    if (file.empty() || !platform::read_text(file, raw)) { error = "Cannot read " + path; return false; }
    if (hash) *hash = core::content_hash(raw);
    if (!platform::utf8_text(raw, error)) return false;
    Value value;
    core::json::ParseError pe;
    if (!core::json::parse(raw, value, pe)) { error = path + ":" + std::to_string(pe.line) + ": " + pe.message; return false; }
    return g.from_json(value, error);
}
bool load(Session& s, const std::string& path, sg::Graph& g, std::string& error, core::ContentHash* hash = nullptr) {
    const std::string file = graph_file_checked(s, path, error);
    return !file.empty() && read_graph(file, path, g, error, hash);
}
CommandResult store(Session& s, const CommandArgs& a, const std::string& path, const sg::Graph& g, std::optional<core::ContentHash> before, Value result) {
    if (result.type() != Type::Object) result = Value(Object{});
    result.set("path", Value(path));
    return graph::save(s, a, path, before, g.write(), [result = std::move(result)](Session& to) {
        to.touch("shadergraph");
        return CommandResult::success(result);
    });
}
// one edit: load, apply, save with the previous document on the undo history
template <typename F> CommandResult edit(Session& s, const CommandArgs& a, F&& op) {
    const std::string path = a.str("path");
    sg::Graph g;
    std::string error;
    core::ContentHash before;
    if (!load(s, path, g, error, &before)) return CommandResult::fail(error);
    const auto canonical = g.write();
    Value result = Value(Object{});
    if (!op(g, error, result)) return CommandResult::fail(error);
    if (canonical == g.write()) { result.set("path", Value(path)); return CommandResult::success(std::move(result)); }
    return store(s, a, path, g, before, std::move(result));
}
// How a graph is generated, made where it is: finding the files a graph may name asks the disk about every document of the project.
std::function<sg::GenerateOptions()> options_for(Session& s, const std::string& path, const CommandArgs& a) {
    const Value* const given = a.get("keywords");
    return [root = std::string(platform::parent_path(graph_file(s, path))), manifest = s.assets() ? s.assets()->manifest_snapshot() : nullptr, dir = assets_dir(s), path, keywords = given != nullptr ? *given : Value()] {
        sg::GenerateOptions o;
        const auto guids = manifest != nullptr ? std::make_shared<const renderer::GraphGuidMap>(renderer::graph_guid_map(*manifest, dir)) : renderer::project_graph_guids(dir);
        o.resolve_subgraph = sg::folder_subgraph_resolver(root, guids);
        o.resolve_include = sg::folder_include_resolver(root, guids);
        o.label = path;
        if (keywords.type() == Type::Object) for (const auto& [name, v] : keywords.as_object()) o.keywords[name] = static_cast<int>(v.as_int());
        return o;
    };
}
const Value& value_or_null(const CommandArgs& a, std::string_view key) { static const Value kNull; const Value* v = a.get(key); return v != nullptr ? *v : kNull; }
float fnum(const CommandArgs& a, std::string_view key) { return static_cast<float>(a.num(key, 0)); }
int inum(const CommandArgs& a, std::string_view key) { return static_cast<int>(a.num(key, -1)); }

CommandResult cmd_new(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!graph_path_ok(s, path)) return CommandResult::fail("path must name a .shadergraph.json below the assets folder");
    if (platform::exists(graph_file(s, path))) return CommandResult::fail(path + " exists");
    const std::string material = a.str("material", "lit");
    if (material != "lit" && material != "unlit") return CommandResult::fail("material is lit or unlit");
    std::string name(platform::file_name(path));
    name = name.substr(0, name.size() - std::string_view(".shadergraph.json").size());
    const sg::Graph g = sg::new_graph(a.str("name", name), material == "lit" ? sg::TargetMaterial::Lit : sg::TargetMaterial::Unlit);
    return store(s, a, path, g, std::nullopt, Value(Object{}));
}
CommandResult cmd_get(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    std::string error;
    const std::string file = graph_file_checked(s, path, error);
    if (file.empty()) return CommandResult::fail(error);
    const auto hash = std::make_shared<core::ContentHash>();
    return answer_beside(s, a, "Read " + std::string(platform::file_name(path)), [file, path, hash, options = options_for(s, path, a)] {
        sg::Graph g;
        std::string why;
        return read_graph(file, path, g, why, hash.get()) ? CommandResult::success(sg::describe(g, options())) : CommandResult::fail(why);
    }, [path, hash](Session& to, CommandResult r) {
        if (!r.ok) return r;
        r.value.set("can_undo", Value(graph::available(to, false, path, *hash)));
        r.value.set("can_redo", Value(graph::available(to, true, path, *hash)));
        return r;
    });
}
CommandResult cmd_add_node(Session& s, const CommandArgs& a) {
    return edit(s, a, [&](sg::Graph& g, std::string& error, Value& result) {
        std::string id;
        const Value& settings = value_or_null(a, "settings");
        if (!sg::add_node(g, a.str("kind"), fnum(a, "x"), fnum(a, "y"), settings.type() == Type::Object ? settings : Value(Object{}), id, error)) return false;
        result.set("node", Value(id));
        return true;
    });
}
CommandResult cmd_remove_node(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::remove_node(g, a.str("node"), error); }); }
CommandResult cmd_connect(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::connect(g, a.str("from"), inum(a, "from_port"), a.str("to"), inum(a, "to_port"), error); }); }
CommandResult cmd_disconnect(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::disconnect(g, a.str("node"), inum(a, "port"), error); }); }
CommandResult cmd_set_input(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::set_input(g, a.str("node"), inum(a, "port"), value_or_null(a, "value"), error); }); }
CommandResult cmd_set_setting(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::set_setting(g, a.str("node"), a.str("key"), value_or_null(a, "value"), error); }); }
CommandResult cmd_move_node(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::move_node(g, a.str("node"), fnum(a, "x"), fnum(a, "y"), error); }); }
std::vector<std::string> node_list(const CommandArgs& a) {
    std::vector<std::string> ids;
    if (const Value* list = a.get("nodes"); list != nullptr && list->type() == Type::Array)
        for (const Value& id : list->as_array()) if (id.type() == Type::String) ids.push_back(id.as_string());
    return ids;
}
Value id_list(const std::vector<std::string>& ids) { Array list; for (const auto& id : ids) list.emplace_back(id); return Value(std::move(list)); }
CommandResult cmd_move_nodes(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::move_nodes(g, node_list(a), fnum(a, "dx"), fnum(a, "dy"), error); }); }
CommandResult cmd_set_group(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::set_group(g, node_list(a), a.str("group"), error); }); }
CommandResult cmd_remove_nodes(Session& s, const CommandArgs& a) {
    return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) {
        const auto named = node_list(a);
        const std::set<std::string> ids(named.begin(), named.end());
        return std::ranges::all_of(ids, [&](const auto& id) { return sg::remove_node(g, id, error); });
    });
}
CommandResult cmd_copy_nodes(Session& s, const CommandArgs& a) {
    sg::Graph g;
    std::string error;
    Value fragment;
    if (!load(s, a.str("path"), g, error) || !sg::copy_nodes(g, node_list(a), fragment, error)) return CommandResult::fail(error);
    return CommandResult::success(obj({{"path", Value(a.str("path"))}, {"fragment", std::move(fragment)}}));
}
CommandResult cmd_paste(Session& s, const CommandArgs& a) {
    return edit(s, a, [&](sg::Graph& g, std::string& error, Value& result) {
        std::vector<std::string> ids;
        if (!sg::paste(g, value_or_null(a, "fragment"), fnum(a, "dx"), fnum(a, "dy"), ids, error)) return false;
        result.set("ids", id_list(ids));
        return true;
    });
}
CommandResult cmd_duplicate(Session& s, const CommandArgs& a) {
    return edit(s, a, [&](sg::Graph& g, std::string& error, Value& result) {
        Value fragment;
        std::vector<std::string> ids;
        if (!sg::copy_nodes(g, node_list(a), fragment, error) || !sg::paste(g, fragment, static_cast<float>(a.num("dx", 32)), static_cast<float>(a.num("dy", 32)), ids, error)) return false;
        result.set("ids", id_list(ids));
        return true;
    });
}
std::string port_text(const Value& p) {
    const Value* name = p.find("name");
    const Value* type = p.find("type");
    return (name != nullptr ? name->as_string() : std::string("?")) + (type != nullptr ? " (" + type->as_string() + ")" : std::string());
}
// The canvas's document of a graph as shadergraph.get describes it.
graph::Document project(const Value& described) {
    graph::Document doc;
    if (const Value* edges = described.find("edges"); edges != nullptr && edges->type() == Type::Array)
        for (const Value& e : edges->as_array())
            doc.edges.push_back({{e.find("from_node")->as_string(), static_cast<int>(e.find("from_port")->as_int())},
                                 {e.find("to_node")->as_string(), static_cast<int>(e.find("to_port")->as_int())}});
    if (const Value* nodes = described.find("nodes"); nodes != nullptr && nodes->type() == Type::Array)
        for (const Value& n : nodes->as_array()) {
            auto& node = doc.nodes.emplace_back();
            node.id = n.find("id")->as_string();
            node.x = static_cast<float>(n.find("x")->as_double());
            node.y = static_cast<float>(n.find("y")->as_double());
            const std::string kind = n.find("kind")->as_string();
            node.last = kind == "Block" || kind == "SubGraphOutput";
            if (const Value* group = n.find("group"); group != nullptr) node.group = group->as_string();
            const Value* title = n.find("title");
            node.title = (title != nullptr ? title->as_string() : kind) + "  " + node.id;
            if (const Value* ports = n.find("ports"); ports != nullptr && ports->type() == Type::Array)
                for (const Value& p : ports->as_array()) {
                    const bool output = p.find("output") != nullptr && p.find("output")->as_bool();
                    const Value* type = p.find("type");
                    node.ports.push_back({static_cast<int>(p.find("id")->as_int()), port_text(p), output, false, -1,
                                          {}, {}, type ? type->as_string() : std::string{}});
                }
        }
    return doc;
}
CommandResult cmd_tidy(Session& s, const CommandArgs& a) {
    return edit(s, a, [&, options = options_for(s, a.str("path"), a)](sg::Graph& g, std::string& error, Value&) {
        const auto only = node_list(a);
        for (const auto& id : only) if (g.find_node(id) == nullptr) { error = "no node " + id; return false; }
        const auto doc = project(sg::describe(g, options()));
        for (const auto& place : graph::tidy(doc, graph::estimate(doc), only))
            if (!sg::move_node(g, place.node, place.x, place.y, error)) return false;
        return true;
    });
}
CommandResult cmd_set_target(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::set_target(g, a.str("field"), value_or_null(a, "value"), error); }); }
CommandResult cmd_add_property(Session& s, const CommandArgs& a) {
    return edit(s, a, [&](sg::Graph& g, std::string& error, Value& result) {
        std::string id;
        if (!sg::add_property(g, a.str("type"), a.str("name"), a.str("reference"), id, error)) return false;
        result.set("property", Value(id));
        return true;
    });
}
CommandResult cmd_remove_property(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::remove_property(g, a.str("property"), error); }); }
CommandResult cmd_set_property(Session& s, const CommandArgs& a) { return edit(s, a, [&](sg::Graph& g, std::string& error, Value&) { return sg::set_property(g, a.str("property"), a.str("field"), value_or_null(a, "value"), error); }); }
CommandResult cmd_add_keyword(Session& s, const CommandArgs& a) {
    return edit(s, a, [&](sg::Graph& g, std::string& error, Value& result) {
        std::string id;
        if (!sg::add_keyword(g, a.str("kind", "boolean"), a.str("name"), a.str("reference"), id, error)) return false;
        result.set("keyword", Value(id));
        return true;
    });
}
CommandResult cmd_add_block(Session& s, const CommandArgs& a) {
    return edit(s, a, [&](sg::Graph& g, std::string& error, Value& result) {
        std::string id;
        if (!sg::add_block(g, a.str("descriptor"), id, error)) return false;
        result.set("node", Value(id));
        return true;
    });
}
CommandResult cmd_undo_redo(Session& s, const CommandArgs& a, bool undo) {
    const std::string path = a.str("path");
    sg::Graph g;
    std::string error;
    core::ContentHash hash;
    if (!load(s, path, g, error, &hash)) return CommandResult::fail(error);
    return graph::restore_file(s, a, !undo, path, hash, [path](Session& to) {
        to.touch("shadergraph");
        return CommandResult::success(obj({{"path", Value(path)}}));
    });
}
CommandResult cmd_undo(Session& s, const CommandArgs& a) { return cmd_undo_redo(s, a, true); }
CommandResult cmd_redo(Session& s, const CommandArgs& a) { return cmd_undo_redo(s, a, false); }
CommandResult generate_graph(const std::string& graph, const std::string& path, const std::shared_ptr<std::string>& out_source, const sg::GenerateOptions& options, const std::string& target, const std::string& profile) {
    sg::Graph g;
    std::string error;
    if (!read_graph(graph, path, g, error)) return CommandResult::fail(error);
    const sg::GeneratedShader gen = sg::generate(g, options);
    Object o;
    o.emplace_back("ok", Value(gen.ok));
    char hash[20];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(gen.hash));
    o.emplace_back("hash", Value(hash));
    o.emplace_back("property_slots", Value(static_cast<std::int64_t>(gen.block_slots)));
    o.emplace_back("requirements", Value(static_cast<std::int64_t>(gen.requirements)));
    auto list = [](const std::vector<std::string>& v) { Array arr; for (const std::string& x : v) arr.emplace_back(x); return Value(std::move(arr)); };
    o.emplace_back("errors", list(gen.errors));
    o.emplace_back("issues", list(gen.issues));
    o.emplace_back("unsupported", list(gen.unsupported));
    if (gen.ok) {
        std::string file;
        if (!sg::write_generated(gen, file, error)) return CommandResult::fail(error);
        o.emplace_back("file", Value(file));
        if (out_source != nullptr) *out_source = gen.source;
        if (!target.empty()) {
            std::string report;
            const bool compiled = sg::compile_generated(file, target, profile, report, error);
            o.emplace_back("compiled", Value(compiled));
            o.emplace_back("report", Value(compiled ? report : error));
        }
    }
    return CommandResult::success(Value(std::move(o)));
}
CommandResult cmd_generate(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path"), given = a.str("out");
    std::string error, out;
    const std::string graph = graph_file_checked(s, path, error);
    if (graph.empty() || (!given.empty() && !caller_path(s, "out", given, Reach::Write, out, error))) return CommandResult::fail(error);
    const auto out_source = !out.empty() ? std::make_shared<std::string>() : nullptr;
    return answer_beside(s, a, "Generate " + std::string(platform::file_name(path)), [graph, path, out_source, options = options_for(s, path, a), target = a.str("target"), profile = a.str("profile")] {
        return generate_graph(graph, path, out_source, options(), target, profile);
    }, [out, out_source](Session& to, CommandResult r) {
        if (!r.ok || out.empty() || out_source == nullptr) return r;
        if (const Value* ok = r.value.find("ok"); ok == nullptr || ok->type() != Type::Bool || !ok->as_bool()) return r;
        std::string written, why;
        if (!write_guarded_output(to, "Generate Shader", out, *out_source, written, why, true)) return CommandResult::fail("cannot write " + out + ": " + why);
        r.value.set("out", Value(written));
        return r;
    });
}
CommandResult cmd_nodes(Session&, const CommandArgs&) { return CommandResult::success(obj({{"nodes", sg::library_json()}})); }
CommandResult cmd_material(Session& s, const CommandArgs& a) {
    // a material asset of the graph with every property at its default
    const std::string path = a.str("path"), out = a.str("out");
    sg::Graph g;
    std::string error;
    if (!load(s, path, g, error)) return CommandResult::fail(error);
    if (out.empty() || !out.ends_with(".material.json") || out.find("..") != std::string::npos) return CommandResult::fail("out must name a .material.json below the assets folder");
    std::string name(platform::file_name(out));
    name = name.substr(0, name.size() - std::string_view(".material.json").size());
    const std::string text = core::json::write(sg::default_material(g, path, name)) + "\n";
    if (name.empty()) return CommandResult::fail("give the material a name");
    std::string file;
    if (s.assets() == nullptr || !s.assets()->file(out, file, error)) return CommandResult::fail(error.empty() ? "no asset database" : error);
    if (s.assets()->package_asset(out)) return CommandResult::fail("a package is read-only");
    std::optional<core::ContentHash> before;
    if (platform::exists(file)) {
        if (a.flag("create_only")) return CommandResult::fail(out + " already exists. Choose a different name.");
        std::string previous;
        if (!platform::read_text(file, previous)) return CommandResult::fail("cannot read " + out);
        before = core::content_hash(previous);
    }
    FilePlan plan("Shader Graph Material " + name);
    plan.write("assets/" + out, text, before);
    plan.with(scanned_state(s, plan));
    return files_first(s, a.command, a, std::move(plan), [out, path](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason);
        to.touch("assets");
        return CommandResult::success(obj({{"path", Value(out)}, {"schema", Value(sg::material_schema_name(path))}}));
    });
}

constexpr CommandParam kPath[] = {{"path", "string", "the graph file below the assets folder (shaders/x.shadergraph.json)", true}};
constexpr CommandParam kNew[] = {{"path", "string", "the new graph file below the assets folder", true}, {"material", "string", "lit (URP Lit stack) or unlit", false}, {"name", "string", "the graph's name (default: the file name)", false}};
constexpr CommandParam kGet[] = {{"path", "string", "the graph file", true}, {"keywords", "object", "keyword values of the variant to describe", false}};
constexpr CommandParam kAddNode[] = {{"path", "string", "the graph file", true}, {"kind", "string", "a node kind (shadergraph.nodes)", true}, {"x", "number", "canvas x", false}, {"y", "number", "canvas y", false}, {"settings", "object", "the node's settings", false}};
constexpr CommandParam kNode[] = {{"path", "string", "the graph file", true}, {"node", "string", "the node id", true}};
constexpr CommandParam kConnect[] = {{"path", "string", "the graph file", true}, {"from", "string", "output node", true}, {"from_port", "number", "output port id", true}, {"to", "string", "input node", true}, {"to_port", "number", "input port id", true}};
constexpr CommandParam kDisconnect[] = {{"path", "string", "the graph file", true}, {"node", "string", "the input's node", true}, {"port", "number", "the input port id", true}};
constexpr CommandParam kSetInput[] = {{"path", "string", "the graph file", true}, {"node", "string", "the node id", true}, {"port", "number", "the input port id", true}, {"value", "any", "the unconnected value: numbers, or an object with value, channel, space, screen, texture", true}};
constexpr CommandParam kSetSetting[] = {{"path", "string", "the graph file", true}, {"node", "string", "the node id", true}, {"key", "string", "the setting (shadergraph.nodes lists each kind's)", true}, {"value", "any", "the value", true}};
constexpr CommandParam kMove[] = {{"path", "string", "the graph file", true}, {"node", "string", "the node id", true}, {"x", "number", "canvas x", true}, {"y", "number", "canvas y", true}, {"merge", "bool", "a drag: merges with the previous move", false}};
constexpr CommandParam kNodeList[] = {{"path", "string", "the graph file", true}, {"nodes", "array", "node ids", true}};
constexpr CommandParam kMoveNodes[] = {{"path", "string", "the graph file", true}, {"nodes", "array", "node ids", true}, {"dx", "number", "canvas offset x", true}, {"dy", "number", "canvas offset y", true}};
constexpr CommandParam kGroup[] = {{"path", "string", "the graph file", true}, {"nodes", "array", "node ids", true}, {"group", "string", "the frame's title; empty takes the nodes out of their frame", true}};
constexpr CommandParam kPaste[] = {{"path", "string", "the graph file", true}, {"fragment", "object", "graph fragment from shadergraph.copy_nodes", true}, {"dx", "number", "canvas offset x", false}, {"dy", "number", "canvas offset y", false}};
constexpr CommandParam kDuplicate[] = {{"path", "string", "the graph file", true}, {"nodes", "array", "node ids", true}, {"dx", "number", "canvas offset x, default 32", false}, {"dy", "number", "canvas offset y, default 32", false}};
constexpr CommandParam kTidy[] = {{"path", "string", "the graph file", true}, {"nodes", "array", "node ids, default all", false}};
constexpr CommandParam kTarget[] = {{"path", "string", "the graph file", true}, {"field", "string", "material, surface, alpha_mode, render_face, alpha_clip, cast_shadows, depth_normals, fog, fog_max, gi_albedo, receive_shadows, shadow_receiver_plane, subsurface, translucency_distance, ztest, zwrite, workflow, allow_material_override, ...", true}, {"value", "any", "the value", true}};
constexpr CommandParam kAddProperty[] = {{"path", "string", "the graph file", true}, {"type", "string", "float, vector2, vector3, vector4, color, boolean, texture2d, texture2d_array, texture3d, cubemap, matrix2, matrix3, matrix4, sampler_state, gradient", true}, {"name", "string", "display name", true}, {"reference", "string", "shader reference (_BaseColor), default from the name", false}};
constexpr CommandParam kProperty[] = {{"path", "string", "the graph file", true}, {"property", "string", "the property id or reference", true}};
constexpr CommandParam kSetProperty[] = {{"path", "string", "the graph file", true}, {"property", "string", "the property id or reference", true}, {"field", "string", "name, reference, value, exposed, hdr, mode, min, max, use_tiling_offset, declaration, ...", true}, {"value", "any", "the value", true}};
constexpr CommandParam kAddKeyword[] = {{"path", "string", "the graph file", true}, {"kind", "string", "boolean or enum", false}, {"name", "string", "display name", true}, {"reference", "string", "the keyword reference (_GLOW)", false}};
constexpr CommandParam kAddBlock[] = {{"path", "string", "the graph file", true}, {"descriptor", "string", "SurfaceDescription.Alpha, VertexDescription.Position, ...", true}};
constexpr CommandParam kGenerate[] = {{"path", "string", "the graph file", true}, {"keywords", "object", "keyword values of the variant", false}, {"out", "string", "also write the Slang to this file", false}, {"target", "string", "compile every entry point: metal, spirv, dxil", false}, {"profile", "string", "the platform profile of the compile (switch)", false}};
constexpr CommandParam kMaterial[] = {{"path", "string", "the graph file", true}, {"out", "string", "the material file to write below the assets folder (x.material.json)", true}, {"create_only", "bool", "refuse an existing file instead of replacing its content", false}};
constexpr CommandParam kShaderCache[] = {{"cache", "string", "shader cache directory (default: active shader cache)", false}, {"trim", "bool", "trim the cache to max_size (or the configured bound) by least recent use", false}, {"max_size", "string", "byte limit for trim, or a number with K, M, G or T", false}};

CommandResult cmd_shader_cache(Session& session, const CommandArgs& args) {
    const bool trim = args.flag("trim");
    std::string cache, cache_error;
    if (const std::string given = args.str("cache"); !given.empty() && !caller_path(session, "cache", given, trim ? Reach::Write : Reach::Read, cache, cache_error)) return CommandResult::fail(cache_error);
    bool has_max_size = false;
    std::uint64_t max_size = 0;
    if (const Value* m = args.get("max_size"); m != nullptr && !m->is_null()) {
        if (m->type() == Type::String) {
            if (!shaders::parse_cache_size(m->as_string(), max_size)) return CommandResult::fail("max_size takes bytes or a number with K, M, G or T");
            has_max_size = true;
        } else if (m->type() == Type::Int && m->as_int() >= 0) {
            max_size = static_cast<std::uint64_t>(m->as_int());
            has_max_size = true;
        } else {
            return CommandResult::fail("max_size takes bytes or a number with K, M, G or T");
        }
    }
    if (has_max_size && !trim) return CommandResult::fail("max_size requires trim=true");
    return answer_beside(session, args, trim ? "Trim the shader cache" : "Look at the shader cache", [trim, has_max_size, max_size, cache] {
        shaders::CacheStats s;
        if (trim) {
            const std::uint64_t limit = has_max_size ? max_size : shaders::cache_max_bytes();
            s = (has_max_size || limit != 0) ? shaders::trim_cache(limit, cache) : shaders::cache_stats(cache);
        } else {
            s = shaders::cache_stats(cache);
        }
        if (!s.ok) return CommandResult::fail(s.error);
        const shaders::SharedStats shared = shaders::shared_stats();
        return CommandResult::success(obj({
            {"directory", Value(s.directory)},
            {"entries", Value(static_cast<std::int64_t>(s.entries))},
            {"bytes", Value(static_cast<std::int64_t>(s.bytes))},
            {"max_bytes", Value(static_cast<std::int64_t>(s.max_bytes))},
            {"removed_entries", Value(static_cast<std::int64_t>(s.removed_entries))},
            {"removed_bytes", Value(static_cast<std::int64_t>(s.removed_bytes))},
            {"shared", obj({{"hits", Value(static_cast<std::int64_t>(shared.hits))}, {"misses", Value(static_cast<std::int64_t>(shared.misses))}, {"refused", Value(static_cast<std::int64_t>(shared.refused))}, {"stored", Value(static_cast<std::int64_t>(shared.stored))}})},
        }));
    });
}

// ---- the panel ----------------------------------------------------------------------------------

std::vector<std::string> graph_files(Session& s) { return assets_ending(s, ".shadergraph.json"); }

class ShaderGraphPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "shadergraph"; }
    bool holds_pointer(Session&) override { return canvas_.dragging(); }
    void tick(Session&, ui::Element&, float) override { canvas_.tick(); }
    void build(Session& s, ui::Element& root) override {
        if (!s.has_project()) { add_child(root, "Label", "", "jage-hint", "No project"); return; }
        const std::vector<std::string> files = graph_files(s);
        if (graph_.empty() && state.type() == Type::Object && state.find("graph") != nullptr) graph_ = state.find("graph")->as_string();
        if (std::find(files.begin(), files.end(), graph_) == files.end()) graph_ = files.empty() ? std::string() : files.front();
        if (shown_ != graph_ || revision_ != s.project_revision()) {
            canvas_.reset();
            if (revision_ != s.project_revision()) fragment_ = Value();
            material_path_.reset();
            status_.clear();
            shown_ = graph_;
            revision_ = s.project_revision();
        }
        state = obj({{"graph", Value(graph_)}});
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& pick = add_child(bar, "Dropdown", "shadergraph-file", "jage-grow");
        std::string choices;
        for (const std::string& f : files) ui::append_choice(choices, f);
        pick.set_attribute("choices", choices.empty() ? "(no graphs)" : choices);
        pick.set_selected_index(static_cast<std::size_t>(std::find(files.begin(), files.end(), graph_) - files.begin()));
        pick.on_change = [this, files](ui::Element& e) { if (e.selected_index() < files.size()) { graph_ = files[e.selected_index()]; dirty = true; } };
        ui::Element& create = add_child(bar, "Button", "shadergraph-new", "", "New Graph");
        create.on_click = [this, &s, files](ui::Element&) {
            int n = 1;
            std::string path;
            do path = "shaders/Graph" + std::to_string(n++) + ".shadergraph.json"; while (std::find(files.begin(), files.end(), path) != files.end());
            after(s, s.run("shadergraph.new", obj({{"path", Value(path)}})), [this, path](Session&, const Value&) { graph_ = path; });
        };
        if (graph_.empty()) { add_child(root, "Label", "", "jage-hint", "No shader graph in the assets folder: New Graph"); return; }
        const CommandResult* const read = graph_read_.now(s, "shadergraph.get", obj({{"path", Value(graph_)}}), graph_turn(s), [this] {
            if (edits_ == 0) canvas_.carried.clear();
            dirty = true;
        });
        if (read == nullptr) { add_child(root, "Label", "", "jage-hint", "Reading " + graph_); return; }
        const CommandResult& got = *read;
        if (!got.ok) { add_child(root, "Label", "", "jage-console--warning", got.error); return; }
        ui::Element& add = add_child(bar, "Dropdown", "shadergraph-add", "");
        std::string kinds = "Add Node...";
        const auto entries = s.graphs.palette.choices("shadergraph");
        for (const auto& entry : entries) ui::append_choice(kinds, entry.kind);
        add.set_attribute("choices", kinds);
        add.set_selected_index(0);
        add.on_change = [this, &s, entries](ui::Element& e) {
            if (e.selected_index() == 0 || e.selected_index() > entries.size()) return;
            after(s, s.run("shadergraph.add_node", obj({{"path", Value(graph_)}, {"kind", Value(entries[e.selected_index() - 1].kind)}, {"x", Value(static_cast<double>((40 - canvas_.view.x) / canvas_.view.zoom))}, {"y", Value(static_cast<double>((40 - canvas_.view.y) / canvas_.view.zoom))}})), [this](Session&, const Value& v) {
                if (const Value* node = v.find("node")) { canvas_.selected = node->as_string(); canvas_.selection = {canvas_.selected}; }
            });
        };
        ui::Element& undo = add_child(bar, "Button", "shadergraph-undo", "", "Undo");
        undo.on_click = [this, &s](ui::Element&) { history(s, "shadergraph.undo"); };
        ui::Element& redo = add_child(bar, "Button", "shadergraph-redo", "", "Redo");
        redo.on_click = [this, &s](ui::Element&) { history(s, "shadergraph.redo"); };
        canvas_.tools(bar, "shadergraph-");
        ui::Element& gen = add_child(bar, "Button", "shadergraph-generate", "", "Generate");
        gen.on_click = [this, &s](ui::Element&) {
            when_answered(s, s.run("shadergraph.generate", obj({{"path", Value(graph_)}})), [this](Session&, const CommandResult& r) {
                if (!r.ok) status_ = r.error;
                else if (!r.value.find("ok")->as_bool()) status_ = r.value.find("errors")->as_array().empty() ? std::string("generation failed") : r.value.find("errors")->as_array()[0].as_string();
                else status_ = "generated " + r.value.find("hash")->as_string() + ", " + std::to_string(r.value.find("property_slots")->as_int()) + " property slots";
                dirty = true;
            });
        };
        const Value* generation = got.value.find("generation");
        const auto* ok = generation != nullptr ? generation->find("ok") : nullptr;
        auto& line = add_child(root, "VisualElement", "shadergraph-actions", "jage-toolbar");
        auto& material = add_child(line, "Button", "shadergraph-new-material", "", "New Material");
        material.set_enabled(ok != nullptr && ok->as_bool() && !material_path_);
        material.on_click = [this, &s](ui::Element&) {
            std::string stem(platform::file_name(graph_));
            stem.resize(stem.size() - std::string_view(".shadergraph.json").size());
            const std::string base = "materials/" + (stem.empty() ? "Material" : stem);
            std::string path = base + ".material.json";
            for (int n = 2; s.assets() != nullptr && platform::exists(s.assets()->checked_file(path)); ++n)
                path = base + std::to_string(n) + ".material.json";
            material_path_ = std::move(path);
            status_.clear();
            dirty = true;
        };
        if (material_path_) material_prompt(s, root, ok != nullptr && ok->as_bool());
        std::string summary = status_;
        if (summary.empty() && generation != nullptr) {
            const Value* errs = generation->find("errors");
            summary = errs != nullptr && errs->type() == Type::Array && !errs->as_array().empty() ? errs->as_array()[0].as_string() : std::string("generates");
        }
        add_child(line, "Label", "shadergraph-status", "jage-dim jage-grow", summary).set_attribute("tooltip", summary);
        graph::Document doc = project(got.value);
        for (const auto& node : doc.nodes) if (node.id == canvas_.selected) chosen_group_ = node.group;
        const Value* selected_node = nullptr;
        if (const Value* nodes = got.value.find("nodes"); nodes != nullptr && nodes->type() == Type::Array)
            for (const Value& n : nodes->as_array()) if (n.find("id")->as_string() == canvas_.selected) selected_node = &n;
        graph::Actions actions;
        actions.changed = [this] { dirty = true; };
        actions.remove = [this, &s] { remove_chosen(s); };
        actions.copy = [this, &s] { copy(s); };
        actions.paste = [this, &s] {
            if (!fragment_.is_null()) added(s, s.run("shadergraph.paste", obj({{"path", Value(graph_)}, {"fragment", fragment_}, {"dx", Value(32)}, {"dy", Value(32)}})));
        };
        actions.duplicate = [this, &s] { if (!canvas_.selection.empty()) added(s, s.run("shadergraph.duplicate", with_nodes(canvas_.selection))); };
        actions.tidy = [this, &s](const std::vector<std::string>& nodes) { after(s, s.run("shadergraph.tidy", with_nodes(nodes))); };
        actions.move_nodes = [this, &s](const std::vector<std::string>& nodes, float dx, float dy) {
            Value args = with_nodes(nodes);
            args.set("dx", Value(static_cast<double>(dx)));
            args.set("dy", Value(static_cast<double>(dy)));
            after(s, s.run("shadergraph.move_nodes", args));
        };
        actions.undo = [this, &s] { history(s, "shadergraph.undo"); };
        actions.redo = [this, &s] { history(s, "shadergraph.redo"); };
        actions.move = [this, &s](const std::string& id, float x, float y) {
            after(s, s.run("shadergraph.move_node", obj({{"path", Value(graph_)}, {"node", Value(id)},
                {"x", Value(static_cast<double>(x))}, {"y", Value(static_cast<double>(y))}})));
        };
        actions.connect = [this, &s](const graph::Socket& a, const graph::Socket& b) {
            after(s, s.run("shadergraph.connect", obj({{"path", Value(graph_)}, {"from", Value(a.node)},
                {"from_port", Value(static_cast<std::int64_t>(a.port))}, {"to", Value(b.node)}, {"to_port", Value(static_cast<std::int64_t>(b.port))}})));
        };
        auto& surface = add_child(root, "VisualElement", "shadergraph-canvas", "jage-grow jage-graph-canvas");
        canvas_.build(surface, doc, "sg-", std::move(actions));
        if (selected_node != nullptr) build_detail(s, root, *selected_node);
    }

private:
    // What the panel does with a command's answer, whether it is there now or when its files are.
    // What a graph's description hangs on: its own file, the undo steps, and the assets a node names.
    std::string graph_turn(Session& s) const {
        platform::FileIdentity file;
        if (s.assets() != nullptr && platform::file_identity(s.assets()->checked_file(graph_), file)) return std::to_string(file.modified_ns) + ":" + std::to_string(file.changed_ns) + ":" + std::to_string(file.size) + ":" + std::to_string(s.assets()->revision());
        return std::to_string(s.version());
    }
    HeldAnswer graph_read_;
    int edits_ = 0;  // asked for and not answered yet
    void after(Session& s, CommandResult r, std::function<void(Session&, const Value&)> then = {}) {
        ++edits_;
        when_answered(s, std::move(r), [this, then = std::move(then)](Session& to, const CommandResult& end) {
            --edits_;
            if (!end.ok) canvas_.carried.clear();
            status_ = end.error;
            dirty = true;
            if (end.ok && then) then(to, end.value);
        });
    }
    void material_prompt(Session& s, ui::Element& root, bool valid) {
        auto& row = add_child(root, "VisualElement", "shadergraph-material", "jage-toolbar");
        add_child(row, "Label", "", "jage-dim", "Assets/");
        auto& path = add_child(row, "TextField", "shadergraph-material-path", "jage-grow", *material_path_);
        path.on_change = [this](ui::Element& field) { material_path_ = field.text(); };
        auto& create = add_child(row, "Button", "shadergraph-material-create", "", "Create");
        create.set_enabled(valid);
        create.on_click = [this, &s, source = graph_, project = revision_](ui::Element&) {
            if (!material_path_ || source != graph_ || project != s.project_revision()) return;
            std::string out = *material_path_;
            if (!out.empty() && !out.ends_with(".material.json")) out += ".material.json";
            after(s, s.run("shadergraph.material", obj({{"path", Value(source)}, {"out", Value(out)}, {"create_only", Value(true)}})), [this, out](Session& to, const Value&) {
                material_path_.reset();
                status_ = "Created " + out;
                const auto inspected = to.run("material.inspect", obj({{"path", Value(out)}}));
                if (!inspected.ok) { status_ += ". " + inspected.error; return; }
                ++to.asset_reveals;
                to.window_request = "show_material";
                to.touch("window");
            });
        };
        auto& cancel = add_child(row, "Button", "shadergraph-material-cancel", "", "Cancel");
        cancel.on_click = [this](ui::Element&) { material_path_.reset(); status_.clear(); dirty = true; };
    }

    Value with_nodes(const std::vector<std::string>& nodes) const {
        Value args = obj({{"path", Value(graph_)}});
        if (!nodes.empty()) args.set("nodes", id_list(nodes));
        return args;
    }
    void remove_chosen(Session& s) {
        if (canvas_.selection.size() > 1) after(s, s.run("shadergraph.remove_nodes", with_nodes(canvas_.selection)), [this](Session&, const Value&) { canvas_.selection.clear(); canvas_.selected.clear(); });
        else if (!canvas_.selected.empty()) remove_node(s, canvas_.selected);
    }
    void copy(Session& s) {
        if (canvas_.selection.empty()) return;
        after(s, s.run("shadergraph.copy_nodes", with_nodes(canvas_.selection)), [this](Session&, const Value& v) { if (const Value* f = v.find("fragment")) fragment_ = *f; });
    }
    void added(Session& s, CommandResult r) {
        after(s, std::move(r), [this](Session&, const Value& v) {
            const Value* ids = v.find("ids");
            if (ids == nullptr || ids->type() != Type::Array) return;
            canvas_.selection.clear();
            for (const Value& id : ids->as_array()) canvas_.selection.push_back(id.as_string());
            canvas_.selected = canvas_.selection.empty() ? std::string() : canvas_.selection.front();
        });
    }

    void history(Session& s, const char* command) {
        after(s, s.run(command, obj({{"path", Value(graph_)}})));
    }

    void remove_node(Session& s, const std::string& id) {
        after(s, s.run("shadergraph.remove_node", obj({{"path", Value(graph_)}, {"node", Value(id)}})), [this](Session&, const Value&) { canvas_.selected.clear(); canvas_.selection.clear(); });
    }

    void build_detail(Session& s, ui::Element& root, const Value& n) {
        const std::string nid = n.find("id")->as_string();
        ui::Element& box = add_child(root, "VisualElement", "shadergraph-detail", "jage-component");
        ui::Element& head = add_child(box, "VisualElement", "", "jage-component__title");
        add_child(head, "Label", "", "jage-title jage-grow", n.find("kind")->as_string() + " " + nid);
        ui::Element& remove = add_child(head, "Button", "shadergraph-remove", "", "Remove");
        remove.on_click = [this, &s, nid](ui::Element&) { remove_node(s, nid); };
        ui::Element& frame = add_child(box, "VisualElement", "", "jage-toolbar");
        add_child(frame, "Label", "", "jage-dim", "Group");
        ui::Element& group = add_child(frame, "TextField", "shadergraph-group", "jage-grow", chosen_group_);
        group.set_attribute("is-delayed", "true");
        group.set_attribute("tooltip", "The title of the frame around the selected nodes");
        group.on_change = [this, &s, nid](ui::Element& field) {
            Value args = with_nodes(canvas_.selection.empty() ? std::vector<std::string>{nid} : canvas_.selection);
            args.set("group", Value(std::string(field.text())));
            after(s, s.run("shadergraph.set_group", args));
        };
        const sg::NodeKind* kind = sg::find_node_kind(n.find("kind")->as_string());
        const Value* settings = n.find("settings");
        if (kind != nullptr)
            for (const sg::SettingDef& d : kind->settings) {
                ui::Element& row = add_child(box, "VisualElement", "", "jage-toolbar");
                add_child(row, "Label", "", "jage-dim", readable_label(d.name)).set_attribute("tooltip", std::string(d.name));
                const Value* current = settings != nullptr ? settings->find(d.name) : nullptr;
                const std::string key(d.name);
                if (d.type == "enum") {
                    ui::Element& dd = add_child(row, "Dropdown", "sg-setting-" + key, "jage-grow");
                    dd.set_attribute("choices", std::string(d.choices));
                    std::vector<std::string> options;
                    std::string scratch;
                    std::string_view rest = d.choices;
                    for (std::string_view text; ui::next_choice(rest, text, scratch);) options.emplace_back(text);
                    const std::string cur = current != nullptr && current->type() == Type::String ? current->as_string() : std::string();
                    dd.set_selected_index(static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, std::find(options.begin(), options.end(), cur) - options.begin())) % std::max<std::size_t>(1, options.size()));
                    dd.on_change = [this, &s, nid, key, options](ui::Element& e) { if (e.selected_index() < options.size()) commit_setting(s, nid, key, Value(options[e.selected_index()])); };
                } else if (d.type == "bool") {
                    ui::Element& t = add_child(row, "Toggle", "sg-setting-" + key, "");
                    t.set_value(current != nullptr && current->type() == Type::Bool && current->as_bool() ? 1.0 : 0.0);
                    t.on_change = [this, &s, nid, key](ui::Element& e) { commit_setting(s, nid, key, Value(e.value() > 0.5)); };
                } else {
                    ui::Element& f = add_child(row, "TextField", "sg-setting-" + key, "jage-grow", current == nullptr ? std::string() : current->type() == Type::String ? current->as_string() : core::json::write(*current));
                    f.set_attribute("is-delayed", "true");
                    const bool number = d.type == "number";
                    const double cur_num = current != nullptr && (current->type() == Type::Double || current->type() == Type::Int) ? current->as_double() : 0.0;
                    f.on_change = [this, &s, nid, key, number, cur_num](ui::Element& e) {
                        Value v(e.text());
                        if (number) {
                            double dval = 0;
                            if (!ui::eval_number_expression(e.text(), cur_num, dval)) return;
                            v = Value(dval);
                        } else if (!e.text().empty() && (e.text()[0] == '[' || e.text()[0] == '{')) { core::json::ParseError perr; Value parsed; if (core::json::parse(e.text(), parsed, perr)) v = parsed; }
                        commit_setting(s, nid, key, v);
                    };
                }
            }
        // unconnected inputs: their values as comma-separated numbers
        if (const Value* ports = n.find("ports"); ports != nullptr && ports->type() == Type::Array)
            for (const Value& p : ports->as_array()) {
                if (p.find("output") != nullptr && p.find("output")->as_bool()) continue;
                const int pid = static_cast<int>(p.find("id")->as_int());
                ui::Element& row = add_child(box, "VisualElement", "", "jage-toolbar");
                add_child(row, "Label", "", "jage-dim", port_text(p));
                if (p.find("connected") != nullptr && p.find("connected")->as_bool()) {
                    ui::Element& cut = add_child(row, "Button", "sg-disconnect-" + std::to_string(pid), "", "Disconnect");
                    cut.on_click = [this, &s, nid, pid](ui::Element&) { after(s, s.run("shadergraph.disconnect", obj({{"path", Value(graph_)}, {"node", Value(nid)}, {"port", Value(static_cast<std::int64_t>(pid))}}))); };
                    continue;
                }
                std::string text;
                std::vector<double> cur_vals;
                if (const Value* v = p.find("value"); v != nullptr && v->type() == Type::Array) for (const Value& x : v->as_array()) { cur_vals.push_back(x.as_double()); text += (text.empty() ? "" : ", ") + core::json::write(x); }
                ui::Element& f = add_child(row, "TextField", "sg-input-" + std::to_string(pid), "jage-grow", text);
                f.set_attribute("is-delayed", "true");
                f.on_change = [this, &s, nid, pid, cur_vals](ui::Element& e) {
                    Array values;
                    const std::string_view t = e.text();
                    std::size_t at = 0, idx = 0;
                    while (at <= t.size()) {
                        const std::size_t comma = t.find(',', at);
                        const std::string_view part = t.substr(at, comma == std::string_view::npos ? t.size() - at : comma - at);
                        double d = 0;
                        const double base = idx < cur_vals.size() ? cur_vals[idx] : 0.0;
                        if (ui::eval_number_expression(part, base, d)) { values.emplace_back(d); ++idx; }
                        if (comma == std::string_view::npos) break;
                        at = comma + 1;
                    }
                    if (values.empty()) return;
                    after(s, s.run("shadergraph.set_input", obj({{"path", Value(graph_)}, {"node", Value(nid)}, {"port", Value(static_cast<std::int64_t>(pid))}, {"value", Value(std::move(values))}})));
                };
            }
    }
    void commit_setting(Session& s, const std::string& nid, const std::string& key, const Value& v) {
        after(s, s.run("shadergraph.set_setting", obj({{"path", Value(graph_)}, {"node", Value(nid)}, {"key", Value(key)}, {"value", v}})));
    }
    graph::Canvas canvas_;
    std::string graph_, shown_, status_, chosen_group_;
    Value fragment_;  // what Copy took
    std::optional<std::string> material_path_;
    std::uint64_t revision_ = 0;
};
}  // namespace

void graph::register_shader_palette(graph::Palette& palette) {
    (void)palette.add("shadergraph", [](std::string_view) {
        std::vector<graph::Choice> entries;
        for (const auto& kind : shadergraph::node_kinds()) if (kind.name != "Block" && kind.name != "SubGraphOutput")
            entries.push_back({std::string(kind.name), std::string(kind.title), std::string(kind.category)});
        return entries;
    });
}

std::unique_ptr<Panel> make_shadergraph_panel() { return std::make_unique<ShaderGraphPanel>(); }

namespace {
std::string confined_graph_file(Session& s, const Value& material) {
    const Value* graph = material.find("graph");
    if (graph == nullptr || graph->type() != Type::String) return {};
    const std::string& gpath = graph->as_string();
    if (!gpath.ends_with(".shadergraph.json") || s.assets() == nullptr) return {};
    return s.assets()->checked_file(gpath);
}
}  // namespace

// A graph material's schema type, registered from its graph file on the first material.get or material.set.
const schema::Type* graph_material_schema(Session& s, const Value& material) {
    const Value* shader = material.find("shader");
    const Value* graph = material.find("graph");
    if (shader == nullptr || shader->type() != Type::String || shader->as_string() != "ShaderGraph" || graph == nullptr || graph->type() != Type::String) return nullptr;
    const std::string full = confined_graph_file(s, material);
    if (full.empty()) return nullptr;
    sg::Graph g;
    std::string error;
    if (!sg::load_graph(full, g, error)) return nullptr;
    return sg::register_material_schema(g, graph->as_string());
}

// A graph material's texture slots: its graph's exposed texture properties by reference name.
std::vector<std::string> graph_material_texture_slots(Session& s, const Value& material) {
    std::vector<std::string> out;
    const std::string full = confined_graph_file(s, material);
    if (full.empty()) return out;
    sg::Graph g;
    std::string error;
    if (!sg::load_graph(full, g, error)) return out;
    for (const sg::Property& p : g.properties) {
        const bool texture = p.type == sg::PropertyType::Texture2D || p.type == sg::PropertyType::Texture2DArray || p.type == sg::PropertyType::Texture3D || p.type == sg::PropertyType::Cubemap;
        if (texture && p.exposed && !p.reference.empty()) out.push_back(p.reference);
    }
    return out;
}

// A graph material's exposed non-global boolean keywords (reference name and default value).
std::vector<std::pair<std::string, bool>> graph_material_keywords(Session& s, const Value& material) {
    std::vector<std::pair<std::string, bool>> out;
    const std::string full = confined_graph_file(s, material);
    if (full.empty()) return out;
    sg::Graph g;
    std::string error;
    if (!sg::load_graph(full, g, error)) return out;
    for (const sg::Keyword& k : g.keywords) {
        if (!k.exposed || k.scope == sg::KeywordScope::Global || k.definition == sg::KeywordDefinition::Predefined || k.reference.empty() || k.reference == "gi_albedo" || k.reference == "fog_max") continue;
        if (k.kind == sg::KeywordKind::Boolean) out.emplace_back(k.reference, k.value != 0);
    }
    return out;
}

void link_shadergraph_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("shadergraph.new", "New Shader Graph", "Shader Graph", "", "creates a shader graph file with URP's Lit or Unlit master stack", kNew, &cmd_new, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.get", "Shader Graph", "Shader Graph", "", "a graph with its nodes, resolved ports and types, edges, properties, keywords, target and generation result", kGet, &cmd_get, true, false, false, None);
JAGE_EDITOR_COMMAND("shadergraph.add_node", "Add Shader Graph Node", "Shader Graph", "", "adds a node of a kind at a canvas position; returns its id", kAddNode, &cmd_add_node, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.remove_node", "Remove Shader Graph Node", "Shader Graph", "", "removes a node and its edges (master stack blocks through their descriptor)", kNode, &cmd_remove_node, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.connect", "Connect Shader Graph Ports", "Shader Graph", "", "connects an output port to an input port (type and cycle checked; replaces the input's edge)", kConnect, &cmd_connect, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.disconnect", "Disconnect Shader Graph Port", "Shader Graph", "", "removes the edge into an input port", kDisconnect, &cmd_disconnect, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.set_input", "Set Shader Graph Input", "Shader Graph", "", "sets an unconnected input's value", kSetInput, &cmd_set_input, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.set_setting", "Set Shader Graph Node Setting", "Shader Graph", "", "sets one of a node's settings (checked against the kind's settings)", kSetSetting, &cmd_set_setting, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.move_node", "Move Shader Graph Node", "Shader Graph", "", "moves a node on the canvas", kMove, &cmd_move_node, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.move_nodes", "Move Shader Graph Selection", "Shader Graph", "", "moves nodes by an offset in one edit", kMoveNodes, &cmd_move_nodes, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.remove_nodes", "Remove Shader Graph Selection", "Shader Graph", "", "removes nodes and their edges in one edit", kNodeList, &cmd_remove_nodes, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.copy_nodes", "Copy Shader Graph Nodes", "Shader Graph", "", "returns a fragment with the nodes, the edges among them and the properties and keywords they read", kNodeList, &cmd_copy_nodes, true, false, false, None);
JAGE_EDITOR_COMMAND("shadergraph.paste", "Paste Shader Graph Nodes", "Shader Graph", "", "adds a fragment's nodes under new ids; returns the ids", kPaste, &cmd_paste, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.duplicate", "Duplicate Shader Graph Nodes", "Shader Graph", "", "copies nodes and the edges among them in one edit; returns the ids", kDuplicate, &cmd_duplicate, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.set_group", "Group Shader Graph Nodes", "Shader Graph", "", "puts nodes into the frame of a title, or takes them out of theirs", kGroup, &cmd_set_group, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.tidy", "Tidy Up Shader Graph", "Shader Graph", "", "orders the nodes in columns along their wires, all or the given ones", kTidy, &cmd_tidy, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.set_target", "Set Shader Graph Target", "Shader Graph", "", "sets a URP target option (material, surface, blend, alpha clip, render face, shadows, depth, the depth-normals prepass, unlit fog, lit fog_max, clipmap gi_albedo)", kTarget, &cmd_set_target, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.add_property", "Add Shader Graph Property", "Shader Graph", "", "adds a blackboard property; returns its id", kAddProperty, &cmd_add_property, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.remove_property", "Remove Shader Graph Property", "Shader Graph", "", "removes a blackboard property no node reads", kProperty, &cmd_remove_property, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.set_property", "Set Shader Graph Property", "Shader Graph", "", "sets a field of a blackboard property", kSetProperty, &cmd_set_property, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.add_keyword", "Add Shader Graph Keyword", "Shader Graph", "", "adds a boolean or enum keyword; returns its id", kAddKeyword, &cmd_add_keyword, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.add_block", "Add Shader Graph Block", "Shader Graph", "", "adds a block to the master stack", kAddBlock, &cmd_add_block, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.undo", "Undo Shader Graph Edit", "Shader Graph", "", "restores the graph file before its last edit", kPath, &cmd_undo, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.redo", "Redo Shader Graph Edit", "Shader Graph", "", "re-applies the last undone edit of the graph file", kPath, &cmd_redo, true, false, true, None);
JAGE_EDITOR_COMMAND("shadergraph.generate", "Generate Shader Graph", "Shader Graph", "", "generates a variant's Slang into the shader cache (and out); with a target, compiles every entry point", kGenerate, &cmd_generate, true, false, false, None);
JAGE_EDITOR_COMMAND("shadergraph.nodes", "Shader Graph Node Library", "Shader Graph", "", "the node library: kinds, categories, ports and settings", {}, &cmd_nodes, false, false, false, None);
JAGE_EDITOR_COMMAND("shadergraph.material", "New Shader Graph Material", "Shader Graph", "", "writes a material asset of a graph with every property at its default", kMaterial, &cmd_material, true, false, true, None);
JAGE_EDITOR_COMMAND("shader.cache", "Shader Cache", "Shaders", "", "reports the size and entry count of the shader derivation cache, or trims it by least recent use (jage shader-cache)", kShaderCache, &cmd_shader_cache, false, false, false, None);
