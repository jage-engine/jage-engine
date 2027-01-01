#include "vfx_graph_canvas.hpp"
#include "vfx_graph_preview.hpp"
#include <algorithm>
#include <map>
#include "jage/core/saturate.hpp"
#include <cmath>
#include "jage/vfx/particle_graph.hpp"
#include "jage/scene/transform.hpp"
#include <memory>
#include <set>
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/vfx/graph_library.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/vfx/graph_compile.hpp"

namespace jage::editor {

vfx::graph::SubgraphResolver vfx_panel::resolver(assets::Database& db, const std::string& path) {
    using Graph = vfx::graph::Graph;
    return [&db, folder = std::string(platform::parent_path(path)),
            cache = std::map<std::string, std::optional<Graph>>{}](std::string_view ref) mutable -> const Graph* {
        if (!ref.ends_with(".vfxsubgraph.json") || !stays_below(ref)) return nullptr;
        const auto relative = ref.starts_with("vfx/") ? std::string(ref) : platform::join(folder, ref);
        auto [it, fresh] = cache.try_emplace(relative);
        if (fresh) {
            const auto file = db.checked_file(relative);
            std::string error;
            Graph sub;
            if (!file.empty() && vfx::graph::load_graph(file, sub, error) && sub.kind != vfx::graph::GraphKind::Effect)
                it->second = std::move(sub);
        }
        return it->second ? &*it->second : nullptr;
    };
}

namespace {
namespace vg = vfx::graph;
using core::json::Object;
using core::json::Value;

constexpr CommandParam kPath{"path", "string", "Effect under vfx/ in the assets folder, ending in .vfxgraph.json", true};
constexpr CommandParam kFile[] = {kPath};
constexpr CommandParam kNew[] = {kPath, {"name", "string", "Effect name, default the file stem"}};

bool arrange(vg::Graph& effect, const vg::SubgraphResolver* resolve, std::string& error) {
    const auto doc = vfx_panel::project(effect, {}, resolve);
    struct Slot {
        const graph::Node* card;
        std::size_t column = 0, incoming = 0;
        std::vector<std::size_t> next;
        bool context = false;
        std::size_t flow_column = 0;
    };
    std::map<std::string, std::size_t> owner;
    std::vector<Slot> slots;
    for (const auto& card : doc.nodes) {
        owner.emplace(card.id, slots.size());
        for (const auto& block : card.blocks) owner.emplace(block.id, slots.size());
        slots.push_back({&card, 0, 0, {}, effect.find_context(card.id) != nullptr});
    }
    for (const auto& wire : doc.edges) {
        const auto src = owner.find(wire.from.node), dst = owner.find(wire.to.node);
        if (src == owner.end() || dst == owner.end() || src->second == dst->second) continue;
        auto& a = slots[src->second];
        auto& b = slots[dst->second];
        a.next.push_back(dst->second);
        ++b.incoming;
    }
    std::size_t flow_offset = 0;
    std::vector<std::size_t> ready;
    for (std::size_t i = 0; i < slots.size(); ++i) if (!slots[i].incoming) ready.push_back(i);
    for (std::size_t i = 0; i < ready.size(); ++i) {
        const auto& a = slots[ready[i]];
        if (a.context) flow_offset = std::max(flow_offset, a.column - a.flow_column);
        for (const auto j : a.next) {
            auto& b = slots[j];
            b.column = std::max(b.column, a.column + 1);
            if (a.context && b.context) b.flow_column = std::max(b.flow_column, a.flow_column + 1);
            if (--b.incoming == 0) ready.push_back(j);
        }
    }
    if (ready.size() != slots.size()) { error = "Resolve cycles before arranging the graph"; return false; }
    // Keep parallel flows aligned and pull each operator up to its leftmost consumer.
    for (auto it = ready.rbegin(); it != ready.rend(); ++it) {
        auto& s = slots[*it];
        std::size_t latest = slots.size() - 1;
        for (const auto j : s.next) latest = std::min(latest, slots[j].column - 1);
        if (s.context) s.column = std::min(flow_offset + s.flow_column, latest);
        else if (!s.next.empty()) s.column = latest;
    }
    std::vector<float> widths(slots.size(), 270), left(slots.size(), 18), top(slots.size(), 18);
    for (const auto& s : slots) widths[s.column] = std::max(widths[s.column], s.card->width + 46);
    for (std::size_t i = 1; i < slots.size(); ++i) left[i] = left[i - 1] + widths[i - 1];
    const auto height = [](const graph::Node& card) {
        const auto pins = std::count_if(card.ports.begin(), card.ports.end(), [](const auto& p) { return !p.flow; });
        return std::max(card.height, 48.0f + 21.0f * static_cast<float>(pins));
    };
    core::json::Array moves;
    for (const bool contexts : {true, false}) for (const auto i : ready) {
        const auto& s = slots[i];
        if (s.context != contexts) continue;
        const float x = left[s.column], y = top[s.column];
        if (s.card->x != x || s.card->y != y)
            moves.emplace_back(Object{{"op", Value("move_node")}, {"node", Value(s.card->id)},
                                      {"x", Value(static_cast<double>(x))}, {"y", Value(static_cast<double>(y))}});
        top[s.column] += height(*s.card) + (contexts ? 32.0f : 80.0f);
        for (const auto& block : s.card->blocks) top[s.column] += height(block);
    }
    if (moves.empty()) return true;
    Value result;
    return vg::apply_edit(effect, Value(Object{{"op", Value("batch")}, {"ops", Value(std::move(moves))}}), result, error, resolve);
}

bool tidy(vg::Graph& effect, const Value* nodes, const vg::SubgraphResolver* resolve, std::string& error) {
    std::vector<std::string> only;
    if (nodes != nullptr && nodes->type() == core::json::Type::Array) for (const auto& id : nodes->as_array()) {
        if (id.type() != core::json::Type::String || effect.find_node(id.as_string()) == nullptr) { error = "nodes names a node the graph does not have"; return false; }
        only.push_back(id.as_string());
    }
    const auto doc = vfx_panel::project(effect, {}, resolve);
    core::json::Array moves;
    for (const auto& place : graph::tidy(doc, graph::estimate(doc), only)) {
        const auto* node = effect.find_node(place.node);
        if (node == nullptr || (node->x == place.x && node->y == place.y)) continue;
        moves.emplace_back(Object{{"op", Value("move_node")}, {"node", Value(place.node)},
                                  {"x", Value(static_cast<double>(place.x))}, {"y", Value(static_cast<double>(place.y))}});
    }
    if (moves.empty()) return true;
    Value result;
    return vg::apply_edit(effect, Value(Object{{"op", Value("batch")}, {"ops", Value(std::move(moves))}}), result, error, resolve);
}

struct FoldState final : CommandState {
    std::set<std::string> nodes;
    std::uint64_t revision = 0;
};

bool record_bounds(vg::Graph& graph, const vg::SubgraphResolver& resolver, double padding, Value& result, std::string& error) {
    if (!std::isfinite(padding) || padding < 0 || padding > 1e6) { error = "Padding must be between zero and one million metres"; return false; }
    for (const auto& edge : graph.edges) {
        const auto* node = graph.find_node(edge.to.node);
        if (node && node->kind == "Initialize" && (edge.to.port == "bounds_center" || edge.to.port == "bounds_size")) {
            error = "Disconnect the driven bounds on " + node->id + " before recording";
            return false;
        }
    }
    std::uint64_t id = 0xffffffffffffffffull;
    while (vfx::bound_graph(id)) --id;
    const auto bound = vfx::bind_graph(id, graph, {}, &resolver);
    struct Binding { std::uint64_t key; ~Binding() { vfx::unbind_graph(key); } } binding{id};
    if (!bound->ok) { error = bound->error; return false; }
    const auto& program = bound->program;
    const double duration = program.stop_finite ? program.stop_bound : 10.0;
    if (program.systems.empty() || !(duration > 0) || duration > 3600) {
        error = "Recording needs a system and a positive duration of at most one hour";
        return false;
    }
    struct Box { double lo[3]{1e30, 1e30, 1e30}, hi[3]{-1e30, -1e30, -1e30}; };
    std::vector<Box> boxes(program.systems.size());
    ecs::World world;
    vfx::System simulation(world);
    simulation.set_gpu(false);
    const auto entity = world.create<scene::Transform, vfx::ParticleGraph>();
    auto& effect = *world.get<vfx::ParticleGraph>(entity);
    effect.asset.id = id;
    effect.auto_random_seed = false;
    effect.seed = 1;
    scene::TransformSystem transforms;
    (void)transforms.update(world);
    const auto frames = core::saturate_cast<int>(std::ceil(duration * 60));
    for (int i = 0; i < frames; ++i) {
        simulation.update(static_cast<float>(std::min(1.0 / 60, duration - i / 60.0)));
        for (const auto& draw : vfx::graph_cpu_draws(simulation)) {
            auto& box = boxes[draw.system];
            for (std::size_t axis = 0; axis < 3; ++axis) {
                box.lo[axis] = std::min(box.lo[axis], static_cast<double>(draw.records->lo[axis]));
                box.hi[axis] = std::max(box.hi[axis], static_cast<double>(draw.records->hi[axis]));
            }
        }
    }
    core::json::Array recorded;
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        const auto& box = boxes[i];
        const auto& init = program.systems[i].initialize;
        vg::PortValue center, size;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if (!(box.hi[axis] >= box.lo[axis])) { error = "No visible CPU particles for " + init; return false; }
            center.numbers.push_back((box.hi[axis] + box.lo[axis]) * 0.5);
            size.numbers.push_back(std::max(0.0001, box.hi[axis] - box.lo[axis] + padding * 2));
        }
        const auto c = vg::port_value_json(center), extent = vg::port_value_json(size);
        if (!vg::set_input(graph, init, "bounds_center", c, error, &resolver) ||
            !vg::set_input(graph, init, "bounds_size", extent, error, &resolver) ||
            !vg::set_setting(graph, init, "bounds", Value("recorded"), error, &resolver)) return false;
        recorded.emplace_back(Object{{"initialize", Value(init)}, {"center", c}, {"size", extent}});
    }
    result.set("seconds", Value(duration));
    result.set("systems", Value(std::move(recorded)));
    return true;
}

CommandResult command(Session& session, const CommandArgs& args, std::string_view op) {
    auto* db = session.assets();
    if (!db) return CommandResult::fail("Open a project with an assets folder");
    const auto path = args.str("path");
    constexpr std::string_view suffix = ".vfxgraph.json";
    std::string folded, error;
    if (!path.starts_with("vfx/") || !path.ends_with(suffix) ||
        platform::file_name(path).size() <= suffix.size() || !stays_below(path) ||
        !platform::fold_relative(path, folded, error) || folded != path)
        return CommandResult::fail(std::string(kPath.doc));
    const auto file = db->checked_file(path);
    if (file.empty() || db->package_asset(path)) return CommandResult::fail("Invalid project effect path " + path);
    const auto changed = [path](Session& to, Value answer) {
        graph_preview(to).invalid = true;
        to.touch("vfxgraph");
        answer.set("path", Value(path));
        return CommandResult::success(std::move(answer));
    };
    std::optional<core::ContentHash> hash;
    vg::Graph effect;
    std::string before;
    if (op == "new") {
        if (platform::exists(file)) return CommandResult::fail(path + " already exists");
        auto name = std::string(platform::file_name(path));
        name.resize(name.size() - suffix.size());
        effect = vg::new_graph(args.str("name", name));
        if (!vg::check(effect, error)) return CommandResult::fail(error);
    } else {
        std::string raw;
        if (!platform::read_text(file, raw)) return CommandResult::fail("Cannot read " + path);
        hash = core::content_hash(raw);
        if (!platform::utf8_text(raw, error) || !vg::read_graph(raw, effect, error)) return CommandResult::fail(path + ": " + error);
        if (op != "get" && op != "compile" && op != "fold" && op != "undo" && op != "redo") before = effect.write();
    }
    const auto resolve = vfx_panel::resolver(*db, path);
    Value result(Object{});
    if (op == "fold" || op == "get") {
        auto& slot = session.command_state("vfxgraph.fold:" + file);
        if (!slot) slot = std::make_unique<FoldState>();
        auto& state = static_cast<FoldState&>(*slot);
        if (state.revision != session.project_revision()) {
            state.nodes.clear();
            state.revision = session.project_revision();
        }
        if (op == "fold") {
            const auto node = args.str("node");
            const auto doc = vfx_panel::project(effect, {}, &resolve);
            if (std::none_of(doc.nodes.begin(), doc.nodes.end(), [&](const auto& n) { return n.id == node && n.can_fold(); }))
                return CommandResult::fail("Expected a flow node with a body");
            if (args.flag("folded")) state.nodes.insert(node);
            else state.nodes.erase(node);
            session.touch("vfxgraph");
        }
        core::json::Array ids;
        for (const auto& id : state.nodes) if (effect.find_node(id)) ids.emplace_back(id);
        result.set("folded", Value(std::move(ids)));
        if (op == "fold") {
            result.set("path", Value(path));
            return CommandResult::success(std::move(result));
        }
    }
    if (op == "compile") {
        const auto profile = args.str("profile");
        vg::Program program;
        const bool ok = vg::compile(effect, {&resolve, profile}, program);
        result.set("ok", Value(ok));
        result.set("program", program.to_json());
    } else if (op == "get") {
        result.set("graph", effect.to_json());
        result.set("issues", vg::issues_json(vg::validate(effect, {{}, &resolve})));
        result.set("can_undo", Value(graph::available(session, false, path, *hash)));
        result.set("can_redo", Value(graph::available(session, true, path, *hash)));
    } else if (op == "undo" || op == "redo") {
        return graph::restore_file(session, args, op == "redo", path, *hash, [changed](Session& to) { return changed(to, Value(Object{})); });
    } else {
        if (op == "arrange") {
            if (!arrange(effect, &resolve, error)) return CommandResult::fail(error);
        } else if (op == "tidy") {
            if (!tidy(effect, args.get("nodes"), &resolve, error)) return CommandResult::fail(error);
        } else if (op == "record_bounds") {
            if (!record_bounds(effect, resolve, args.num("padding", 0.1), result, error)) return CommandResult::fail(error);
        } else if (op != "new") {
            Value edit = args.params;
            edit.set("op", Value(std::string(op)));
            if (!vg::apply_edit(effect, edit, result, error, &resolve)) return CommandResult::fail(error);
        }
        auto bytes = effect.write();
        if (bytes != before) {
            return graph::save(session, args, path, hash, std::move(bytes), [changed, result](Session& to) { return changed(to, result); });
        }
    }
    result.set("path", Value(path));
    return CommandResult::success(std::move(result));
}

CommandResult nodes(Session&, const CommandArgs&) {
    return CommandResult::success(Value(Object{{"nodes", vg::library_json()}}));
}

JAGE_EDITOR_COMMAND("vfxgraph.nodes", "VFX Graph Node Library", "VFX Graph", "", "Lists contexts, blocks, operators, ports and settings", {}, &nodes, false, false, false, None);

#define JAGE_VFX_COMMAND(op, title, doc, fields, records) \
    JAGE_EDITOR_COMMAND("vfxgraph." op, title, "VFX Graph", "", doc, fields, \
        [](Session& s, const CommandArgs& a) { return command(s, a, op); }, true, false, records, None)

JAGE_VFX_COMMAND("new", "New VFX Graph", "Creates an empty particle effect", kNew, true);
JAGE_VFX_COMMAND("arrange", "Arrange VFX Graph", "Places flow contexts from left to right with operators below", kFile, true);
constexpr CommandParam kTidy[] = {kPath, {"nodes", "array", "Node ids, default all"}};
JAGE_VFX_COMMAND("tidy", "Tidy Up VFX Graph", "Orders the nodes in columns along their wires, all or the given ones", kTidy, true);
JAGE_VFX_COMMAND("get", "Inspect VFX Graph", "Reads the graph, validation issues and history state", kFile, false);
constexpr CommandParam kCompile[] = {kPath, {"profile", "string", "Validation profile or budget row"}};
JAGE_VFX_COMMAND("compile", "Compile VFX Graph", "Compiles the effect and returns its systems and diagnostics", kCompile, false);
JAGE_VFX_COMMAND("undo", "Undo VFX Graph Edit", "Restores the previous version of this effect", kFile, true);
JAGE_VFX_COMMAND("redo", "Redo VFX Graph Edit", "Restores the next version of this effect", kFile, true);

constexpr CommandParam kRecord[] = {kPath, {"padding", "number", "Extra metres on each side, default 0.1"}};
JAGE_VFX_COMMAND("record_bounds", "Record VFX Bounds", "Measures particle extents on the CPU and saves every system box in one edit", kRecord, true);

constexpr CommandParam kFold[] = {kPath,
    {"node", "string", "Flow node id", true},
    {"folded", "bool", "Hide the body when true, show it when false", true},
};
JAGE_VFX_COMMAND("fold", "Fold VFX Graph Node", "Sets the node view in this session and returns the folded ids", kFold, false);

constexpr CommandParam kAddContext[] = {kPath,
    {"kind", "string", "Node kind in vfxgraph.nodes", true},
    {"x", "number", "Canvas x", false},
    {"y", "number", "Canvas y", false},
    {"settings", "object", "Initial node settings", false},
};
JAGE_VFX_COMMAND("add_context", "Add Context in VFX Graph", "a context node, result id", kAddContext, true);

constexpr CommandParam kAddBlock[] = {kPath,
    {"context", "string", "Context id", true},
    {"kind", "string", "Node kind in vfxgraph.nodes", true},
    {"index", "number", "Block index, default append", false},
    {"settings", "object", "Initial node settings", false},
};
JAGE_VFX_COMMAND("add_block", "Add Block in VFX Graph", "a block at index of the context's list (-1 or absent: the end), result id", kAddBlock, true);

constexpr CommandParam kMoveBlock[] = {kPath,
    {"block", "string", "Block id", true},
    {"context", "string", "Context id", true},
    {"index", "number", "Block index, default append", false},
};
JAGE_VFX_COMMAND("move_block", "Move Block in VFX Graph", "a block to index of a context's list", kMoveBlock, true);

constexpr CommandParam kAddNode[] = {kPath,
    {"kind", "string", "Node kind in vfxgraph.nodes", true},
    {"x", "number", "Canvas x", false},
    {"y", "number", "Canvas y", false},
    {"settings", "object", "Initial node settings", false},
};
JAGE_VFX_COMMAND("add_node", "Add Node in VFX Graph", "an operator node, result id", kAddNode, true);

constexpr CommandParam kRemoveNode[] = {kPath,
    {"node", "string", "Node id", true},
};
JAGE_VFX_COMMAND("remove_node", "Remove Node in VFX Graph", "a node with its edges, a context takes its blocks", kRemoveNode, true);

constexpr CommandParam kMoveNode[] = {kPath,
    {"node", "string", "Node id", true},
    {"x", "number", "Canvas x", true},
    {"y", "number", "Canvas y", true},
};
JAGE_VFX_COMMAND("move_node", "Move Node in VFX Graph", "a node's canvas position", kMoveNode, true);

constexpr CommandParam kSetGroup[] = {kPath,
    {"node", "string", "Node id", true},
    {"group", "string", "Group name or empty to clear", true},
};
JAGE_VFX_COMMAND("set_group", "Set Group in VFX Graph", "a node's canvas group, empty for none", kSetGroup, true);

constexpr CommandParam kConnect[] = {kPath,
    {"from", "array", "[node, port key] or [node, port key, field]", true},
    {"to", "array", "[node, port key] or [node, port key, field]", true},
};
JAGE_VFX_COMMAND("connect", "Connect in VFX Graph", "a data edge, from and to are [node, port key] or [node, port key, field]", kConnect, true);

constexpr CommandParam kDisconnect[] = {kPath,
    {"to", "array", "[node, port key] or [node, port key, field]", true},
};
JAGE_VFX_COMMAND("disconnect", "Disconnect in VFX Graph", "the data edge into [node, port key] or [node, port key, field]", kDisconnect, true);

constexpr CommandParam kConnectFlow[] = {kPath,
    {"from", "array", "[node, slot]", true},
    {"to", "array", "[node, slot]", true},
};
JAGE_VFX_COMMAND("connect_flow", "Connect Flow in VFX Graph", "a flow edge, from and to are [node, slot]", kConnectFlow, true);

constexpr CommandParam kDisconnectFlow[] = {kPath,
    {"from", "array", "[node, slot]", true},
    {"to", "array", "[node, slot]", true},
};
JAGE_VFX_COMMAND("disconnect_flow", "Disconnect Flow in VFX Graph", "a flow edge", kDisconnectFlow, true);

constexpr CommandParam kSetInput[] = {kPath,
    {"node", "string", "Node id", true},
    {"port", "string", "Stable input port key", true},
    {"value", "any", "Typed JSON value", true},
};
JAGE_VFX_COMMAND("set_input", "Set Input in VFX Graph", "an unconnected input's value, null: the port default", kSetInput, true);

constexpr CommandParam kSetSetting[] = {kPath,
    {"node", "string", "Node id", true},
    {"key", "string", "Setting key", true},
    {"value", "any", "Typed JSON value", true},
};
JAGE_VFX_COMMAND("set_setting", "Set Setting in VFX Graph", "a setting, null removes it", kSetSetting, true);

constexpr CommandParam kAddProperty[] = {kPath,
    {"type", "string", "Type", true},
    {"name", "string", "Name", true},
};
JAGE_VFX_COMMAND("add_property", "Add Property in VFX Graph", "a blackboard property, result id", kAddProperty, true);

constexpr CommandParam kRemoveProperty[] = {kPath,
    {"property", "string", "Property name or id", true},
};
JAGE_VFX_COMMAND("remove_property", "Remove Property in VFX Graph", "a property no Property operator reads", kRemoveProperty, true);

constexpr CommandParam kSetProperty[] = {kPath,
    {"property", "string", "Property name or id", true},
    {"field", "string", "Property field", true},
    {"value", "any", "Typed JSON value", true},
};
JAGE_VFX_COMMAND("set_property", "Set Property in VFX Graph", "name, value, range, hdr, exposed or category of a property", kSetProperty, true);

constexpr CommandParam kAddAttribute[] = {kPath,
    {"name", "string", "Name", true},
    {"type", "string", "Type", true},
};
JAGE_VFX_COMMAND("add_attribute", "Add Attribute in VFX Graph", "a custom attribute", kAddAttribute, true);

constexpr CommandParam kRemoveAttribute[] = {kPath,
    {"name", "string", "Name", true},
};
JAGE_VFX_COMMAND("remove_attribute", "Remove Attribute in VFX Graph", "a custom attribute no node names", kRemoveAttribute, true);

constexpr CommandParam kSetTier[] = {kPath,
    {"row", "string", "Budget row", true},
    {"node", "string", "Node id", true},
    {"key", "string", "Setting key", true},
    {"value", "any", "Typed JSON value", true},
};
JAGE_VFX_COMMAND("set_tier", "Set Tier in VFX Graph", "a budget row's override of a system or an output, null removes it", kSetTier, true);

constexpr CommandParam kSetName[] = {kPath,
    {"name", "string", "Name", true},
};
JAGE_VFX_COMMAND("set_name", "Set Name in VFX Graph", "the graph's name", kSetName, true);

constexpr CommandParam kBatch[] = {kPath,
    {"ops", "array", "Edit operations in order", true},
};
JAGE_VFX_COMMAND("batch", "Batch in VFX Graph", "several operations as one: all of them or none", kBatch, true);

constexpr CommandParam kMoveNodes[] = {kPath,
    {"nodes", "array", "Selected node ids", true}, {"dx", "number", "Canvas offset x", true},
    {"dy", "number", "Canvas offset y", true}};
constexpr CommandParam kMoveProperty[] = {kPath,
    {"property", "string", "Property id or name", true}, {"index", "number", "New blackboard index", true}};
constexpr CommandParam kCopyNodes[] = {kPath, {"nodes", "array", "Selected node ids", true}};
constexpr CommandParam kPaste[] = {kPath,
    {"fragment", "object", "Graph fragment from copy_nodes", true}, {"dx", "number", "Canvas offset x"},
    {"dy", "number", "Canvas offset y"}, {"context", "string", "Destination for loose blocks"}};
constexpr CommandParam kDuplicate[] = {kPath,
    {"nodes", "array", "Selected node ids", true}, {"dx", "number", "Canvas offset x"}, {"dy", "number", "Canvas offset y"}};

JAGE_VFX_COMMAND("move_nodes", "Move VFX Graph Selection", "Moves a selection in one edit", kMoveNodes, true);
JAGE_VFX_COMMAND("move_property", "Move VFX Property", "Changes blackboard order", kMoveProperty, true);
JAGE_VFX_COMMAND("copy_nodes", "Copy VFX Graph Selection", "Returns a graph fragment without editing the effect", kCopyNodes, false);
JAGE_VFX_COMMAND("paste", "Paste VFX Graph Selection", "Pastes a fragment and returns new ids", kPaste, true);
JAGE_VFX_COMMAND("duplicate", "Duplicate VFX Graph Selection", "Duplicates selected nodes and their internal connections", kDuplicate, true);

#undef JAGE_VFX_COMMAND
}  // namespace

void link_vfx_graph_commands() noexcept {}
}  // namespace jage::editor
