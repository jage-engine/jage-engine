#include "vfx_graph_canvas.hpp"
#include "key_editor.hpp"
#include "jage/editor/panels.hpp"

#include <algorithm>
#include <map>
#include <utility>

namespace jage::editor::vfx_panel {
namespace {
namespace vg = vfx::graph;
using core::json::Value;

void data_ports(graph::Node& node, const std::vector<vg::PortSpec>& specs, bool output) {
    for (const auto& spec : specs) {
        node.ports.push_back({0, readable_label(spec.name) + " (" + std::string(vg::port_type_name(spec.type)) + ")", output, false, -1, spec.key, {}, std::string(vg::port_type_name(spec.type))});
        const auto fields = vg::port_fields(spec.type);
        for (std::size_t field = 0; field < fields.size(); ++field) {
            const auto& part = fields[field];
            node.ports.push_back({0, readable_label(spec.name) + "." + std::string(part.name), output, false, static_cast<int>(field), spec.key, {}, std::string(vg::port_type_name(part.type))});
        }
    }
}

Value address(const graph::Socket& socket) {
    core::json::Array ref{Value(socket.node), socket.flow ? Value(socket.port) : Value(socket.key)};
    if (!socket.flow && socket.field >= 0) ref.emplace_back(static_cast<std::int64_t>(socket.field));
    return Value(std::move(ref));
}
}  // namespace

std::vector<graph::Choice> choices(std::string_view context) {
    std::vector<graph::Choice> result;
    const auto* host = context.empty() ? nullptr : vg::find_kind(context);
    if (!context.empty() && (!host || host->node_class != vg::NodeClass::Context)) return result;
    for (const auto& k : vg::node_kinds()) {
        if (host) {
            if (k.node_class != vg::NodeClass::Block || (k.contexts & vg::context_bit(host->context)) == 0) continue;
        } else if (k.node_class == vg::NodeClass::Block) continue;
        result.push_back({k.kind, k.title, k.category});
    }
    return result;
}

graph::Document project(const vg::Graph& effect, const std::vector<vg::Issue>& issues, const vg::SubgraphResolver* subgraphs) {
    graph::Document doc;
    std::map<std::string, std::string> problems;
    for (const auto& issue : issues) if (!issue.node.empty()) problems.try_emplace(issue.node, issue.message);
    std::map<std::string, graph::Node> cards;
    for (const auto& n : effect.nodes) {
        auto& card = cards[n.id];
        card.id = n.id;
        card.x = n.x;
        card.y = n.y;
        const auto* k = vg::find_kind(n.kind);
        card.title = k ? k->title : n.kind;
        card.group = n.group;
        if (const auto it = problems.find(n.id); it != problems.end()) card.issue = it->second;
        if (!k) continue;
        if (n.kind == "Property") {
            const auto* property = effect.find_property(n.setting("property"));
            if (property && (property->type == vg::PropertyType::Curve || property->type == vg::PropertyType::Gradient))
                card.preview = [id = n.id, value = property->value](ui::Element& box) {
                    build_key_preview(box, "vfx-preview-" + id, value);
                };
        }
        if (n.kind == "Note") {
            card.title_class = "jage-vfx-note";
            card.note = n.setting("text");
            card.width = static_cast<float>(std::clamp(n.setting_number("width", 240), 80.0, 4096.0));
            card.height = static_cast<float>(std::clamp(n.setting_number("height", 120), 40.0, 4096.0));
        }
        if (k->node_class == vg::NodeClass::Context) {
            if (k->context == vg::ContextKind::Spawn) card.title_class = "jage-vfx-spawn";
            else if (k->context == vg::ContextKind::Initialize) card.title_class = "jage-vfx-init";
            else if (k->context == vg::ContextKind::Update) card.title_class = "jage-vfx-update";
            else if (vg::is_output(k->context)) card.title_class = "jage-vfx-output";
        }
        if (k->flow_inputs || k->flow_outputs) card.width = 224;
        for (int i = 0; i < k->flow_inputs; ++i) {
            const auto name = k->context == vg::ContextKind::Spawn ? (i == 0 ? "Start" : "Stop") : "In";
            card.ports.push_back({i, name, false, true});
        }
        vg::NodePorts ports;
        std::string error;
        if (vg::node_ports(effect, n, ports, error, subgraphs)) {
            data_ports(card, ports.inputs, false);
            data_ports(card, ports.outputs, true);
        } else if (card.issue.empty()) card.issue = error;
        for (int i = 0; i < k->flow_outputs; ++i) card.ports.push_back({i, "Out", true, true});
    }
    for (const auto& issue : issues) {
        const auto it = cards.find(issue.node);
        if (it == cards.end() || issue.port.empty()) continue;
        for (auto& pin : it->second.ports) if (pin.key == issue.port && pin.field == issue.field) pin.issue = issue.message;
    }
    for (const auto& ctx : effect.contexts) {
        auto host = cards.find(ctx.node);
        if (host == cards.end()) continue;
        for (const auto& id : ctx.blocks) {
            const auto child = cards.find(id);
            if (child == cards.end() || child == host) continue;
            if (!child->second.group.empty()) child->second.title = child->second.group + " / " + child->second.title;  // no frame inside a context
            host->second.blocks.push_back(std::move(child->second));
            cards.erase(child);
        }
    }
    for (const auto& n : effect.nodes) if (auto it = cards.find(n.id); it != cards.end()) doc.nodes.push_back(std::move(it->second));
    for (const auto& e : effect.edges)
        doc.edges.push_back({{e.from.node, 0, false, e.from.field, e.from.port}, {e.to.node, 0, false, e.to.field, e.to.port}});
    for (const auto& e : effect.flow)
        doc.edges.push_back({{e.from_node, e.from_slot, true}, {e.to_node, e.to_slot, true}});
    return doc;
}

graph::Actions actions(Edit edit, std::function<void()> changed) {
    using core::json::Object;
    graph::Actions result;
    result.changed = std::move(changed);
    result.fold = [edit](const std::string& id, bool folded) {
        edit(Value(Object{{"op", Value("fold")}, {"node", Value(id)}, {"folded", Value(folded)}}));
    };
    result.connect = [edit](const graph::Socket& from, const graph::Socket& to) {
        if (from.flow == to.flow) edit(Value(Object{{"op", Value(from.flow ? "connect_flow" : "connect")},
                                                   {"from", address(from)}, {"to", address(to)}}));
    };
    result.move = [edit](const std::string& id, float x, float y) {
        edit(Value(Object{{"op", Value("move_node")}, {"node", Value(id)},
                          {"x", Value(static_cast<double>(x))}, {"y", Value(static_cast<double>(y))}}));
    };
    result.move_nodes = [edit](const std::vector<std::string>& ids, float dx, float dy) {
        core::json::Array nodes;
        for (const auto& id : ids) nodes.emplace_back(id);
        edit(Value(Object{{"op", Value("move_nodes")}, {"nodes", Value(std::move(nodes))},
                          {"dx", Value(static_cast<double>(dx))}, {"dy", Value(static_cast<double>(dy))}}));
    };
    result.reorder = [edit](const std::string& host, const std::string& block, std::size_t index) {
        edit(Value(Object{{"op", Value("move_block")}, {"context", Value(host)}, {"block", Value(block)},
                          {"index", Value(static_cast<std::int64_t>(index))}}));
    };
    return result;
}

}  // namespace jage::editor::vfx_panel
