// Edit operations on the VFX graph document: each works on a copy and commits it only when the copy passes check (manual 49).
#include "jage/vfx/graph_tools.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <map>
#include <set>

#include "jage/core/saturate.hpp"
#include "jage/vfx/graph_library.hpp"

namespace jage::vfx::graph {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

template <typename F>
bool edit(Graph& g, std::string& error, std::string_view op, F&& f) {
    Graph copy = g;
    if (!f(copy)) return false;
    copy.canonicalise();
    if (!check(copy, error)) {
        error = std::string(op) + ": " + error;
        return false;
    }
    g = std::move(copy);
    return true;
}

bool merged_settings(const Graph& g, const NodeKind& k, const Value& given, Value& out, std::string& error) {
    out = default_settings(k);
    if (given.is_null()) return true;
    if (given.type() != Type::Object) { error = "settings: an object"; return false; }
    Value canon;
    if (!canonical_json(given, canon)) { error = "settings: finite values with unique keys"; return false; }
    for (const auto& [key, val] : canon.as_object()) {
        if (!setting_valid(g, k, key, val, error)) return false;
        out.set(key, val);
    }
    Value sorted;
    if (!canonical_json(out, sorted)) { error = "settings: finite values"; return false; }
    out = std::move(sorted);
    return true;
}

bool known_ports(const Graph& g, const Node& n, NodePorts& ports, std::string& error, const SubgraphResolver* subgraphs) {
    if (find_kind(n.kind) == nullptr) { error = "node " + n.id + ": unknown kind " + n.kind + " takes no edits of its ports"; return false; }
    if (!node_ports(g, n, ports, error, subgraphs)) { error = "node " + n.id + ": " + error; return false; }
    return true;
}

bool field_type(PortType t, int field, PortType& out) {
    out = t;
    if (field < -1) return false;
    if (field < 0) return true;
    const auto fields = port_fields(t);
    if (field >= static_cast<int>(fields.size())) return false;
    out = fields[static_cast<std::size_t>(field)].type;
    return true;
}

bool reaches(const Graph& g, const std::string& from, const std::string& to) {
    std::vector<std::string> stack{from};
    std::set<std::string> seen;
    while (!stack.empty()) {
        const std::string id = stack.back();
        stack.pop_back();
        if (id == to) return true;
        if (!seen.insert(id).second) continue;
        for (const Edge& e : g.edges) if (e.from.node == id) stack.push_back(e.to.node);
    }
    return false;
}

// keeps every input and edge on its port by key; drops those whose key is gone or whose type no longer fits
void prune_ports(Graph& g, const std::string& id, const SubgraphResolver* subgraphs) {
    const Node* n = g.find_node(id);
    NodePorts ports;
    std::string ignored;
    if (n == nullptr || !node_ports(g, *n, ports, ignored, subgraphs)) return;
    Node* m = g.find_node(id);
    for (auto it = m->inputs.begin(); it != m->inputs.end();) {
        std::string e;
        const PortSpec* spec = find_port(ports.inputs, it->first);
        it = spec != nullptr && value_fits(spec->type, it->second, e) ? std::next(it) : m->inputs.erase(it);
    }
    std::erase_if(g.edges, [&](const Edge& e) {
        if (e.to.node != id && e.from.node != id) return false;
        const Node* a = g.find_node(e.from.node);
        const Node* b = g.find_node(e.to.node);
        NodePorts pa, pb;
        std::string why;
        const bool ka = a != nullptr && node_ports(g, *a, pa, why, subgraphs);
        const bool kb = b != nullptr && node_ports(g, *b, pb, why, subgraphs);
        const PortSpec* fs = ka ? find_port(pa.outputs, e.from.port) : nullptr;
        const PortSpec* ts = kb ? find_port(pb.inputs, e.to.port) : nullptr;
        if ((ka && fs == nullptr) || (kb && ts == nullptr)) return true;
        if (fs == nullptr || ts == nullptr) return false;
        PortType from = PortType::Float, to = PortType::Float;
        return !field_type(fs->type, e.from.field, from) || !field_type(ts->type, e.to.field, to) || !convertible(from, to);
    });
}

bool identifier(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64 || (name[0] >= '0' && name[0] <= '9')) return false;
    return std::all_of(name.begin(), name.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; });
}

PortValue property_default(PropertyType t) {
    PortValue v;
    const PortType pt = property_port_type(t);
    if (pt == PortType::Curve) { v.form = ValueForm::Curve; v.curve = {CurveKey{0, 0, 1, 1}, CurveKey{1, 1, 1, 1}}; return v; }
    if (pt == PortType::Gradient) {
        v.form = ValueForm::Gradient;
        v.gradient.colors = {ColorKey{0, schema::Color{1, 1, 1, 1}}, ColorKey{1, schema::Color{1, 1, 1, 1}}};
        v.gradient.alphas = {ParticleAlphaKey{0, 1}, ParticleAlphaKey{1, 1}};
        return v;
    }
    if (is_asset(pt)) { v.form = ValueForm::Asset; return v; }
    v.numbers.assign(component_count(pt), t == PropertyType::Color ? 1.0 : 0.0);
    return v;
}

std::string next_property_id(const Graph& g) {
    std::uint64_t top = 0;
    for (const Property& p : g.properties) {
        if (p.id.size() < 2 || p.id[0] != 'p') continue;
        std::uint64_t n = 0;
        bool digits = true;
        for (std::size_t i = 1; i < p.id.size(); ++i) {
            if (p.id[i] < '0' || p.id[i] > '9' || n > 1000000000000ull) { digits = false; break; }
            n = n * 10 + static_cast<std::uint64_t>(p.id[i] - '0');
        }
        if (digits) top = std::max(top, n);
    }
    return "p" + std::to_string(top + 1);
}
}  // namespace

Graph new_graph(std::string_view name, GraphKind kind) {
    Graph g;
    g.name = std::string(name);
    g.kind = kind;
    if (kind == GraphKind::Block) {
        Node n;
        n.id = g.new_node_id();
        n.kind = "SubgraphBlocks";
        n.settings = default_settings(*find_kind("SubgraphBlocks"));
        g.contexts.push_back(Context{n.id, {}});
        g.nodes.push_back(std::move(n));
    }
    return g;
}

bool add_context(Graph& g, std::string_view kind, float x, float y, const Value& settings, std::string& id, std::string& error) {
    const NodeKind* k = find_kind(kind);
    if (k == nullptr || k->node_class != NodeClass::Context) { error = "add_context: " + std::string(kind) + " is not a context kind"; return false; }
    if (k->context == ContextKind::SubgraphBlocks) { error = "add_context: a block sub-graph has its one SubgraphBlocks context from new_graph"; return false; }
    if (g.kind != GraphKind::Effect) { error = "add_context: contexts belong to effects"; return false; }
    if (!std::isfinite(x) || !std::isfinite(y)) { error = "add_context: a finite position"; return false; }
    std::string made;
    const bool ok = edit(g, error, "add_context", [&](Graph& c) {
        Node n;
        n.id = c.new_node_id();
        n.kind = std::string(kind);
        n.x = x;
        n.y = y;
        if (!merged_settings(c, *k, settings, n.settings, error)) { error = "add_context: " + error; return false; }
        made = n.id;
        c.contexts.push_back(Context{n.id, {}});
        c.nodes.push_back(std::move(n));
        return true;
    });
    if (ok) id = made;
    return ok;
}

bool add_block(Graph& g, std::string_view context, std::string_view kind, int index, const Value& settings, std::string& id, std::string& error) {
    const NodeKind* k = find_kind(kind);
    if (k == nullptr || k->node_class != NodeClass::Block) { error = "add_block: " + std::string(kind) + " is not a block kind"; return false; }
    const Context* ctx = g.find_context(context);
    if (ctx == nullptr) { error = "add_block: " + std::string(context) + " is not a context"; return false; }
    const Node* cn = g.find_node(context);
    const NodeKind* ck = find_kind(cn->kind);
    if (ck == nullptr) { error = "add_block: " + std::string(context) + " is a context of an unknown kind"; return false; }
    if (ck->context != ContextKind::SubgraphBlocks && (k->contexts & context_bit(ck->context)) == 0) { error = "add_block: " + std::string(kind) + " does not sit in " + cn->kind; return false; }
    if (index < -1 || index > static_cast<int>(ctx->blocks.size())) { error = "add_block: index " + std::to_string(index) + " outside 0 to " + std::to_string(ctx->blocks.size()); return false; }
    std::string made;
    const bool ok = edit(g, error, "add_block", [&](Graph& c) {
        Node n;
        n.id = c.new_node_id();
        n.kind = std::string(kind);
        if (!merged_settings(c, *k, settings, n.settings, error)) { error = "add_block: " + error; return false; }
        made = n.id;
        Context* target = c.find_context(context);
        target->blocks.insert(index < 0 ? target->blocks.end() : target->blocks.begin() + index, n.id);
        c.nodes.push_back(std::move(n));
        return true;
    });
    if (ok) id = made;
    return ok;
}

bool move_block(Graph& g, std::string_view block, std::string_view context, int index, std::string& error) {
    const Context* from = g.context_of(block);
    if (from == nullptr) { error = "move_block: " + std::string(block) + " is not a block"; return false; }
    const Context* to = g.find_context(context);
    if (to == nullptr) { error = "move_block: " + std::string(context) + " is not a context"; return false; }
    const std::size_t size_after = to->blocks.size() - (from == to ? 1 : 0);
    if (index < -1 || index > static_cast<int>(size_after)) { error = "move_block: index " + std::to_string(index) + " outside 0 to " + std::to_string(size_after); return false; }
    const std::string from_node = from->node;
    return edit(g, error, "move_block", [&](Graph& c) {
        Context* src = c.find_context(from_node);
        std::erase(src->blocks, std::string(block));
        Context* dst = c.find_context(context);
        dst->blocks.insert(index < 0 ? dst->blocks.end() : dst->blocks.begin() + index, std::string(block));
        return true;
    });
}

bool add_node(Graph& g, std::string_view kind, float x, float y, const Value& settings, std::string& id, std::string& error) {
    const NodeKind* k = find_kind(kind);
    if (k == nullptr || k->node_class != NodeClass::Operator) { error = "add_node: " + std::string(kind) + " is not an operator kind"; return false; }
    if (!std::isfinite(x) || !std::isfinite(y)) { error = "add_node: a finite position"; return false; }
    std::string made;
    const bool ok = edit(g, error, "add_node", [&](Graph& c) {
        Node n;
        n.id = c.new_node_id();
        n.kind = std::string(kind);
        n.x = x;
        n.y = y;
        if (!merged_settings(c, *k, settings, n.settings, error)) { error = "add_node: " + error; return false; }
        if (n.kind == "Property" && n.setting("property").empty()) { error = "add_node: a Property operator names a property"; return false; }
        made = n.id;
        c.nodes.push_back(std::move(n));
        return true;
    });
    if (ok) id = made;
    return ok;
}

bool remove_node(Graph& g, std::string_view id, std::string& error) {
    const Node* n = g.find_node(id);
    if (n == nullptr) { error = "remove_node: no node " + std::string(id); return false; }
    if (n->kind == "SubgraphBlocks") { error = "remove_node: a block sub-graph keeps its SubgraphBlocks context"; return false; }
    return edit(g, error, "remove_node", [&](Graph& c) {
        std::set<std::string> gone{std::string(id)};
        if (const Context* ctx = c.find_context(id)) gone.insert(ctx->blocks.begin(), ctx->blocks.end());
        std::erase_if(c.nodes, [&](const Node& x) { return gone.count(x.id) != 0; });
        std::erase_if(c.contexts, [&](const Context& x) { return gone.count(x.node) != 0; });
        for (Context& ctx : c.contexts) std::erase_if(ctx.blocks, [&](const std::string& b) { return gone.count(b) != 0; });
        std::erase_if(c.edges, [&](const Edge& e) { return gone.count(e.from.node) != 0 || gone.count(e.to.node) != 0; });
        std::erase_if(c.flow, [&](const FlowEdge& e) { return gone.count(e.from_node) != 0 || gone.count(e.to_node) != 0; });
        std::erase_if(c.tiers, [&](const TierOverride& t) { return gone.count(t.node) != 0; });
        return true;
    });
}

bool move_node(Graph& g, std::string_view id, float x, float y, std::string& error) {
    if (g.find_node(id) == nullptr) { error = "move_node: no node " + std::string(id); return false; }
    if (!std::isfinite(x) || !std::isfinite(y)) { error = "move_node: a finite position"; return false; }
    return edit(g, error, "move_node", [&](Graph& c) { c.find_node(id)->x = x; c.find_node(id)->y = y; return true; });
}

bool move_nodes(Graph& g, std::span<const std::string> ids, float dx, float dy, std::string& error) {
    for (const std::string& id : ids)
        if (g.find_node(id) == nullptr) { error = "move_nodes: no node " + id; return false; }
    if (!std::isfinite(dx) || !std::isfinite(dy)) { error = "move_nodes: a finite offset"; return false; }
    for (const std::string& id : ids) {
        const Node* n = g.find_node(id);
        if (!std::isfinite(n->x + dx) || !std::isfinite(n->y + dy)) { error = "move_nodes: " + id + " would leave the finite canvas"; return false; }
    }
    const std::set<std::string> unique(ids.begin(), ids.end());
    Graph copy = g;
    for (const std::string& id : unique) {
        Node* n = copy.find_node(id);
        n->x = static_cast<float>(canonical_number(static_cast<double>(n->x + dx)));
        n->y = static_cast<float>(canonical_number(static_cast<double>(n->y + dy)));
    }
    g = std::move(copy);
    return true;
}

bool set_group(Graph& g, std::string_view id, std::string_view group, std::string& error) {
    if (g.find_node(id) == nullptr) { error = "set_group: no node " + std::string(id); return false; }
    return edit(g, error, "set_group", [&](Graph& c) { c.find_node(id)->group = std::string(group); return true; });
}

bool connect(Graph& g, const PortRef& from, const PortRef& to, std::string& error, const SubgraphResolver* subgraphs) {
    const Node* a = g.find_node(from.node);
    const Node* b = g.find_node(to.node);
    if (a == nullptr || b == nullptr) { error = "connect: no node " + (a == nullptr ? from.node : to.node); return false; }
    if (from.node == to.node) { error = "connect: a node does not feed itself"; return false; }
    NodePorts pa, pb;
    if (!known_ports(g, *a, pa, error, subgraphs) || !known_ports(g, *b, pb, error, subgraphs)) { error = "connect: " + error; return false; }
    const PortSpec* fs = find_port(pa.outputs, from.port);
    const PortSpec* ts = find_port(pb.inputs, to.port);
    if (fs == nullptr) { error = "connect: " + a->kind + " has no output '" + from.port + "'"; return false; }
    if (ts == nullptr) { error = "connect: " + b->kind + " has no input '" + to.port + "'"; return false; }
    PortType ft = PortType::Float, tt = PortType::Float;
    if (!field_type(fs->type, from.field, ft)) { error = "connect: output " + from.port + " has no field " + std::to_string(from.field); return false; }
    if (!field_type(ts->type, to.field, tt)) { error = "connect: input " + to.port + " has no field " + std::to_string(to.field); return false; }
    if (!convertible(ft, tt)) { error = "connect: " + std::string(port_type_name(ft)) + " does not convert to " + std::string(port_type_name(tt)); return false; }
    if (reaches(g, to.node, from.node)) { error = "connect: the edge closes a cycle"; return false; }
    return edit(g, error, "connect", [&](Graph& c) {
        std::erase_if(c.edges, [&](const Edge& e) { return e.to.node == to.node && e.to.port == to.port && (to.field < 0 || e.to.field < 0 || e.to.field == to.field); });
        c.edges.push_back(Edge{from, to});
        return true;
    });
}

bool disconnect(Graph& g, const PortRef& to, std::string& error) {
    if (std::none_of(g.edges.begin(), g.edges.end(), [&](const Edge& e) { return e.to == to; })) { error = "disconnect: no edge into " + to.node + "." + to.port; return false; }
    return edit(g, error, "disconnect", [&](Graph& c) { std::erase_if(c.edges, [&](const Edge& e) { return e.to == to; }); return true; });
}

bool connect_flow(Graph& g, std::string_view from, int from_slot, std::string_view to, int to_slot, std::string& error) {
    for (const std::string_view id : {from, to})
        if (const Node* n = g.find_node(id); n == nullptr || find_kind(n->kind) == nullptr) { error = "connect_flow: " + std::string(id) + (n == nullptr ? " is no node" : " is of an unknown kind"); return false; }
    if (from_slot < 0 || to_slot < 0) { error = "connect_flow: slots are 0 or more"; return false; }
    const FlowEdge f{std::string(from), from_slot, std::string(to), to_slot};
    if (std::find(g.flow.begin(), g.flow.end(), f) != g.flow.end()) { error = "connect_flow: the flow edge exists"; return false; }
    return edit(g, error, "connect_flow", [&](Graph& c) { c.flow.push_back(f); return true; });
}

bool disconnect_flow(Graph& g, std::string_view from, int from_slot, std::string_view to, int to_slot, std::string& error) {
    const FlowEdge f{std::string(from), from_slot, std::string(to), to_slot};
    if (std::find(g.flow.begin(), g.flow.end(), f) == g.flow.end()) { error = "disconnect_flow: no such flow edge"; return false; }
    return edit(g, error, "disconnect_flow", [&](Graph& c) { std::erase(c.flow, f); return true; });
}

bool set_input(Graph& g, std::string_view node, std::string_view port, const Value& value, std::string& error, const SubgraphResolver* subgraphs) {
    const Node* n = g.find_node(node);
    if (n == nullptr) { error = "set_input: no node " + std::string(node); return false; }
    NodePorts ports;
    if (!known_ports(g, *n, ports, error, subgraphs)) { error = "set_input: " + error; return false; }
    const PortSpec* spec = find_port(ports.inputs, port);
    if (spec == nullptr) { error = "set_input: " + n->kind + " has no input '" + std::string(port) + "'"; return false; }
    PortValue v;
    if (!value.is_null()) {
        if (!port_value_from_json(value, v, error) || !value_fits(spec->type, v, error)) { error = "set_input: " + spec->key + ": " + error; return false; }
    }
    const bool reset = value.is_null() || core::json::write(port_value_json(v)) == core::json::write(port_value_json(spec->value));
    return edit(g, error, "set_input", [&](Graph& c) {
        Node* m = c.find_node(node);
        if (reset) m->inputs.erase(std::string(port));
        else m->inputs[std::string(port)] = std::move(v);
        return true;
    });
}

bool set_setting(Graph& g, std::string_view node, std::string_view key, const Value& value, std::string& error, const SubgraphResolver* subgraphs) {
    const Node* n = g.find_node(node);
    if (n == nullptr) { error = "set_setting: no node " + std::string(node); return false; }
    const NodeKind* k = find_kind(n->kind);
    if (k == nullptr) { error = "set_setting: " + std::string(node) + " is of an unknown kind"; return false; }
    Value canon;
    if (!value.is_null()) {
        if (!canonical_json(value, canon) || !setting_valid(g, *k, key, canon, error)) { error = "set_setting: " + (error.empty() ? std::string("finite values") : error); return false; }
    } else if (find_setting(*k, key) == nullptr) {
        error = "set_setting: " + n->kind + " has no setting " + std::string(key);
        return false;
    }
    if (n->kind == "Property" && key == "property" && value.is_null()) { error = "set_setting: a Property operator names a property"; return false; }
    return edit(g, error, "set_setting", [&](Graph& c) {
        Node* m = c.find_node(node);
        if (value.is_null()) m->settings.erase(key);
        else m->settings.set(key, canon);
        prune_ports(c, std::string(node), subgraphs);
        return true;
    });
}

bool add_property(Graph& g, std::string_view type, std::string_view name, std::string& id, std::string& error) {
    PropertyType t = PropertyType::Float;
    if (!property_type_from_name(type, t)) { error = "add_property: unknown type '" + std::string(type) + "'"; return false; }
    if (name.empty() || name.size() > kMaxPropertyText) { error = "add_property: a name of 1 to 128 bytes"; return false; }
    if (g.find_property(name) != nullptr) { error = "add_property: a property named or with the id " + std::string(name) + " exists"; return false; }
    const std::string made = next_property_id(g);
    const bool ok = edit(g, error, "add_property", [&](Graph& c) {
        Property p;
        p.id = made;
        p.name = std::string(name);
        p.type = t;
        p.value = property_default(t);
        c.properties.push_back(std::move(p));
        return true;
    });
    if (ok) id = made;
    return ok;
}

bool remove_property(Graph& g, std::string_view id_or_name, std::string& error) {
    const Property* p = g.find_property(id_or_name);
    if (p == nullptr) { error = "remove_property: no property " + std::string(id_or_name); return false; }
    const std::string pid = p->id;
    for (const Node& n : g.nodes)
        if (n.kind == "Property" && n.setting("property") == pid) { error = "remove_property: node " + n.id + " reads it"; return false; }
    return edit(g, error, "remove_property", [&](Graph& c) { std::erase_if(c.properties, [&](const Property& x) { return x.id == pid; }); return true; });
}

bool set_property(Graph& g, std::string_view id_or_name, std::string_view field, const Value& value, std::string& error) {
    const Property* p = g.find_property(id_or_name);
    if (p == nullptr) { error = "set_property: no property " + std::string(id_or_name); return false; }
    const std::string pid = p->id;
    Property q = *p;
    if (field == "name") {
        if (value.type() != Type::String) { error = "set_property: name is a text"; return false; }
        q.name = value.as_string();
    } else if (field == "value") {
        if (!port_value_from_json(value, q.value, error) || !value_fits(property_port_type(q.type), q.value, error)) { error = "set_property: value: " + error; return false; }
    } else if (field == "range") {
        if (value.is_null()) q.has_range = false;
        else {
            if (value.type() != Type::Array || value.as_array().size() != 2 || !value.as_array()[0].is_number() || !value.as_array()[1].is_number() ||
                !std::isfinite(value.as_array()[0].as_double()) || !std::isfinite(value.as_array()[1].as_double())) { error = "set_property: range is [min, max] or null"; return false; }
            q.has_range = true;
            q.range_min = canonical_number(value.as_array()[0].as_double());
            q.range_max = canonical_number(value.as_array()[1].as_double());
        }
    } else if (field == "hdr" || field == "exposed") {
        if (value.type() != Type::Bool) { error = "set_property: " + std::string(field) + " is true or false"; return false; }
        (field == "hdr" ? q.hdr : q.exposed) = value.as_bool();
    } else if (field == "category") {
        if (value.type() != Type::String) { error = "set_property: category is a text"; return false; }
        q.category = value.as_string();
    } else {
        error = "set_property: fields are name, value, range, hdr, exposed and category";
        return false;
    }
    return edit(g, error, "set_property", [&](Graph& c) {
        for (Property& x : c.properties) if (x.id == pid) x = q;
        return true;
    });
}

bool move_property(Graph& g, std::string_view id_or_name, int index, std::string& error) {
    const Property* p = g.find_property(id_or_name);
    if (p == nullptr) { error = "move_property: no property " + std::string(id_or_name); return false; }
    if (index < 0 || index >= static_cast<int>(g.properties.size())) { error = "move_property: index " + std::to_string(index) + " outside 0 to " + std::to_string(g.properties.size() - 1); return false; }
    const std::string pid = p->id;
    return edit(g, error, "move_property", [&](Graph& c) {
        const auto it = std::find_if(c.properties.begin(), c.properties.end(), [&](const Property& x) { return x.id == pid; });
        Property moved = std::move(*it);
        c.properties.erase(it);
        c.properties.insert(c.properties.begin() + index, std::move(moved));
        return true;
    });
}

bool add_attribute(Graph& g, std::string_view name, std::string_view type, std::string& error) {
    AttributeType t = AttributeType::Float;
    if (!attribute_type_from_name(type, t)) { error = "add_attribute: type is float, int, uint, bool or vector2 to vector4"; return false; }
    if (!identifier(name)) { error = "add_attribute: an identifier of 1 to 64 characters"; return false; }
    if (find_standard_attribute(name) != nullptr || g.find_attribute(name) != nullptr) { error = "add_attribute: an attribute named " + std::string(name) + " exists"; return false; }
    return edit(g, error, "add_attribute", [&](Graph& c) { c.attributes.push_back(CustomAttribute{std::string(name), t}); return true; });
}

bool remove_attribute(Graph& g, std::string_view name, std::string& error) {
    if (g.find_attribute(name) == nullptr) { error = "remove_attribute: no custom attribute " + std::string(name); return false; }
    for (const Node& n : g.nodes) {
        const NodeKind* k = find_kind(n.kind);
        if (k == nullptr) continue;
        for (const SettingSpec& s : k->settings)
            if (s.kind == SettingKind::Attribute && n.setting(s.name) == name) { error = "remove_attribute: node " + n.id + " names it"; return false; }
    }
    return edit(g, error, "remove_attribute", [&](Graph& c) { std::erase_if(c.attributes, [&](const CustomAttribute& a) { return a.name == name; }); return true; });
}

bool set_tier(Graph& g, std::string_view row, std::string_view node, std::string_view key, const Value& value, std::string& error) {
    const auto rows = budget_rows();
    if (std::find(rows.begin(), rows.end(), row) == rows.end()) { error = "set_tier: row is desktop, low, mobile or web"; return false; }
    const Node* n = g.find_node(node);
    const NodeKind* k = n != nullptr ? find_kind(n->kind) : nullptr;
    if (k == nullptr || (k->context != ContextKind::Initialize && !is_output(k->context))) { error = "set_tier: " + std::string(node) + " is not an Initialize or an output"; return false; }
    Value canon;
    if (!value.is_null() && (!canonical_json(value, canon) || !tier_setting_valid(k->context, key, canon, error))) { error = "set_tier: " + error; return false; }
    return edit(g, error, "set_tier", [&](Graph& c) {
        auto it = std::find_if(c.tiers.begin(), c.tiers.end(), [&](const TierOverride& t) { return t.row == row && t.node == node; });
        if (it == c.tiers.end()) {
            if (value.is_null()) return true;
            c.tiers.push_back(TierOverride{std::string(row), std::string(node), Value(Object{})});
            it = c.tiers.end() - 1;
        }
        if (value.is_null()) it->settings.erase(key);
        else it->settings.set(key, canon);
        if (it->settings.as_object().empty()) c.tiers.erase(it);
        return true;
    });
}

// ---- copy, paste, duplicate -------------------------------------------------------------

bool copy_nodes(const Graph& g, std::span<const std::string> ids, Value& fragment, std::string& error) {
    if (ids.empty()) { error = "copy_nodes: no nodes"; return false; }
    std::set<std::string> take;
    for (const std::string& id : ids) {
        if (g.find_node(id) == nullptr) { error = "copy_nodes: no node " + id; return false; }
        if (g.find_node(id)->kind == "SubgraphBlocks") { error = "copy_nodes: the SubgraphBlocks context is not copied"; return false; }
        take.insert(id);
        if (const Context* c = g.find_context(id)) take.insert(c->blocks.begin(), c->blocks.end());
    }
    Graph f;
    f.name = g.name;
    Array loose;
    for (const Node& n : g.nodes) {
        if (take.count(n.id) == 0) continue;
        f.nodes.push_back(n);
        if (n.kind == "Property")
            if (const Property* p = g.find_property(n.setting("property")); p != nullptr && f.find_property(p->id) == nullptr) f.properties.push_back(*p);
        const NodeKind* k = find_kind(n.kind);
        if (k != nullptr)
            for (const SettingSpec& s : k->settings)
                if (s.kind == SettingKind::Attribute)
                    if (const CustomAttribute* a = g.find_attribute(n.setting(s.name)); a != nullptr && f.find_attribute(a->name) == nullptr) f.attributes.push_back(*a);
    }
    for (const Context& c : g.contexts)
        if (take.count(c.node) != 0) f.contexts.push_back(c);
    for (const Context& c : g.contexts) {
        if (take.count(c.node) != 0) continue;
        for (const std::string& b : c.blocks)
            if (take.count(b) != 0) loose.emplace_back(Object{{"block", Value(b)}, {"context", Value(c.node)}});
    }
    for (const Edge& e : g.edges) if (take.count(e.from.node) != 0 && take.count(e.to.node) != 0) f.edges.push_back(e);
    for (const FlowEdge& e : g.flow) if (take.count(e.from_node) != 0 && take.count(e.to_node) != 0) f.flow.push_back(e);
    Object o;
    o.emplace_back("format", Value("jage-vfxgraph-fragment"));
    o.emplace_back("version", Value(kVersion));
    o.emplace_back("graph", f.to_json());
    o.emplace_back("loose_blocks", Value(std::move(loose)));
    fragment = Value(std::move(o));
    return true;
}

bool paste(Graph& g, const Value& fragment, float dx, float dy, std::string_view context, std::vector<std::string>& ids, std::string& error) {
    if (fragment.type() != Type::Object || fragment.find("format") == nullptr || fragment.find("format")->as_string() != "jage-vfxgraph-fragment") { error = "paste: not a jage-vfxgraph-fragment"; return false; }
    if (const Value* v = fragment.find("version"); v == nullptr || v->type() != Type::Int || v->as_int() < 1 || v->as_int() > kVersion) { error = "paste: fragment version " + std::string(v != nullptr ? core::json::write_line(*v) : "none") + ", this engine reads 1 to " + std::to_string(kVersion); return false; }
    if (!std::isfinite(dx) || !std::isfinite(dy)) { error = "paste: a finite offset"; return false; }
    const Value* doc = fragment.find("graph");
    Graph f;
    if (doc == nullptr || !detail::parse_unchecked(*doc, f, error)) { error = "paste: " + error; return false; }
    if (f.nodes.empty()) { error = "paste: an empty fragment"; return false; }
    std::map<std::string, std::string> property_ids;
    for (const Property& p : f.properties) {
        const Property* here = g.find_property(p.name);
        if (here == nullptr || here->name != p.name || here->type != p.type) { error = "paste: the graph has no " + std::string(property_type_name(p.type)) + " property named " + p.name; return false; }
        property_ids[p.id] = here->id;
    }
    for (const CustomAttribute& a : f.attributes) {
        const CustomAttribute* here = g.find_attribute(a.name);
        if (here == nullptr || here->type != a.type) { error = "paste: the graph has no " + std::string(attribute_type_name(a.type)) + " attribute named " + a.name; return false; }
    }
    std::vector<std::pair<std::string, std::string>> loose;
    if (const Value* l = fragment.find("loose_blocks"); l != nullptr && l->type() == Type::Array)
        for (const Value& e : l->as_array()) {
            const Value* b = e.find("block");
            const Value* c = e.find("context");
            if (b == nullptr || c == nullptr || b->type() != Type::String || c->type() != Type::String) { error = "paste: loose_blocks are {block, context}"; return false; }
            const std::string target = context.empty() ? c->as_string() : std::string(context);
            if (g.find_context(target) == nullptr) { error = "paste: block " + b->as_string() + " needs a context, " + target + " is none"; return false; }
            loose.emplace_back(b->as_string(), target);
        }
    std::vector<std::string> made;
    const bool ok = edit(g, error, "paste", [&](Graph& c) {
        std::map<std::string, std::string> id_of;
        for (const Node& n : f.nodes) {
            id_of[n.id] = c.new_node_id();
            made.push_back(id_of[n.id]);
        }
        auto map_id = [&](const std::string& id) { const auto it = id_of.find(id); return it != id_of.end() ? it->second : id; };
        for (const Node& n : f.nodes) {
            Node m = n;
            m.id = id_of[n.id];
            m.x = static_cast<float>(canonical_number(static_cast<double>(n.x + dx)));
            m.y = static_cast<float>(canonical_number(static_cast<double>(n.y + dy)));
            if (m.kind == "Property") {
                const auto it = property_ids.find(n.setting("property"));
                if (it == property_ids.end()) { error = "paste: node " + n.id + " reads a property the fragment does not carry"; return false; }
                m.settings.set("property", Value(it->second));
            }
            c.nodes.push_back(std::move(m));
        }
        for (const Context& ctx : f.contexts) {
            Context m{map_id(ctx.node), {}};
            for (const std::string& b : ctx.blocks) m.blocks.push_back(map_id(b));
            c.contexts.push_back(std::move(m));
        }
        for (const auto& [block, target] : loose) {
            if (id_of.count(block) == 0) { error = "paste: loose block " + block + " is not in the fragment"; return false; }
            c.find_context(target)->blocks.push_back(id_of[block]);
        }
        for (const Edge& e : f.edges) c.edges.push_back(Edge{PortRef{map_id(e.from.node), e.from.port, e.from.field}, PortRef{map_id(e.to.node), e.to.port, e.to.field}});
        for (const FlowEdge& e : f.flow) c.flow.push_back(FlowEdge{map_id(e.from_node), e.from_slot, map_id(e.to_node), e.to_slot});
        return true;
    });
    if (ok) ids = std::move(made);
    return ok;
}

bool duplicate(Graph& g, std::span<const std::string> ids, float dx, float dy, std::vector<std::string>& made, std::string& error) {
    Value fragment;
    if (!copy_nodes(g, ids, fragment, error)) { error = "duplicate: " + error.substr(error.find(": ") + 2); return false; }
    if (!paste(g, fragment, dx, dy, {}, made, error)) { error = "duplicate: " + error.substr(error.find(": ") + 2); return false; }
    return true;
}

// ---- operations as JSON ---------------------------------------------------------------

namespace {
constexpr std::array<EditOp, 26> kOps = {{
    {"add_context", "kind x? y? settings?", "a context node; result id"},
    {"add_block", "context kind index? settings?", "a block at index of the context's list (-1 or absent: the end); result id"},
    {"move_block", "block context index?", "a block to index of a context's list"},
    {"add_node", "kind x? y? settings?", "an operator node; result id"},
    {"remove_node", "node", "a node with its edges; a context takes its blocks"},
    {"move_node", "node x y", "a node's canvas position"},
    {"move_nodes", "nodes dx dy", "several nodes by one offset"},
    {"set_group", "node group", "a node's canvas group, empty for none"},
    {"connect", "from to", "a data edge; from and to are [node, port key] or [node, port key, field]"},
    {"disconnect", "to", "the data edge into [node, port key] or [node, port key, field]"},
    {"connect_flow", "from to", "a flow edge; from and to are [node, slot]"},
    {"disconnect_flow", "from to", "a flow edge"},
    {"set_input", "node port value", "an unconnected input's value by port key; null: the port default"},
    {"set_setting", "node key value", "a setting; null removes it"},
    {"add_property", "type name", "a blackboard property; result id"},
    {"remove_property", "property", "a property no Property operator reads"},
    {"set_property", "property field value", "name, value, range, hdr, exposed or category of a property"},
    {"move_property", "property index", "a property to index of the blackboard"},
    {"add_attribute", "name type", "a custom attribute"},
    {"remove_attribute", "name", "a custom attribute no node names"},
    {"set_tier", "row node key value", "a budget row's override of a system or an output; null removes it"},
    {"set_name", "name", "the graph's name"},
    {"copy_nodes", "nodes", "a fragment of the nodes, changes nothing; result fragment"},
    {"paste", "fragment dx? dy? context?", "a fragment with new ids; result ids"},
    {"duplicate", "nodes dx? dy?", "copy and paste in one; result ids"},
    {"batch", "ops", "several operations as one edit, all of them or none; \"$k\", \"$k.i\" and \"$k.fragment\" name what operation k made"},
}};

bool arg_string(const Value& op, std::string_view key, std::string& out, std::string& error, bool required = true) {
    const Value* v = op.find(key);
    if (v == nullptr) {
        if (!required) return true;
        error = std::string(key) + " missing";
        return false;
    }
    if (v->type() != Type::String) { error = std::string(key) + ": a string"; return false; }
    out = v->as_string();
    return true;
}
bool arg_number(const Value& op, std::string_view key, double& out, std::string& error, bool required = true) {
    const Value* v = op.find(key);
    if (v == nullptr) {
        if (!required) return true;
        error = std::string(key) + " missing";
        return false;
    }
    if (!v->is_number() || !std::isfinite(v->as_double())) { error = std::string(key) + ": a number"; return false; }
    out = v->as_double();
    return true;
}
bool arg_int(const Value& op, std::string_view key, int& out, std::string& error, bool required = true) {
    const Value* v = op.find(key);
    if (v == nullptr) {
        if (!required) return true;
        error = std::string(key) + " missing";
        return false;
    }
    if (v->type() != Type::Int) { error = std::string(key) + ": an integer"; return false; }
    out = core::saturate_cast<int>(v->as_double());
    return true;
}
bool arg_ids(const Value& op, std::string_view key, std::vector<std::string>& out, std::string& error) {
    const Value* v = op.find(key);
    if (v == nullptr || v->type() != Type::Array) { error = std::string(key) + ": an array of node ids"; return false; }
    for (const Value& e : v->as_array()) {
        if (e.type() != Type::String) { error = std::string(key) + ": an array of node ids"; return false; }
        out.push_back(e.as_string());
    }
    return true;
}
bool arg_ref(const Value& op, std::string_view key, PortRef& out, std::string& error) {
    const Value* v = op.find(key);
    const bool shape = v != nullptr && v->type() == Type::Array && (v->as_array().size() == 2 || v->as_array().size() == 3) && v->as_array()[0].type() == Type::String &&
                       v->as_array()[1].type() == Type::String && (v->as_array().size() == 2 || v->as_array()[2].type() == Type::Int);
    if (!shape) { error = std::string(key) + ": [node, port key] or [node, port key, field]"; return false; }
    out.node = v->as_array()[0].as_string();
    out.port = v->as_array()[1].as_string();
    out.field = v->as_array().size() == 3 ? core::saturate_cast<int>(v->as_array()[2].as_double()) : -1;
    return true;
}
bool arg_slot(const Value& op, std::string_view key, std::string& node, int& slot, std::string& error) {
    const Value* v = op.find(key);
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != 2 || v->as_array()[0].type() != Type::String || v->as_array()[1].type() != Type::Int) { error = std::string(key) + ": [node, slot]"; return false; }
    node = v->as_array()[0].as_string();
    slot = core::saturate_cast<int>(v->as_array()[1].as_double());
    return true;
}
const Value& arg_value(const Value& op, std::string_view key) {
    static const Value kNull;
    const Value* v = op.find(key);
    return v != nullptr ? *v : kNull;
}
Value ids_json(const std::vector<std::string>& ids) {
    Array a;
    for (const std::string& id : ids) a.emplace_back(id);
    return Value(std::move(a));
}

bool small_index(std::string_view text, std::size_t& out) {
    if (text.empty() || text.size() > 6) return false;
    const auto r = std::from_chars(text.data(), text.data() + text.size(), out);
    return r.ec == std::errc{} && r.ptr == text.data() + text.size();
}

// "$k", "$k.i" and "$k.fragment" inside a batch operation, replaced by what operation k made
bool substitute(Value& v, const std::vector<Value>& results, std::string& error, int depth = 0) {
    if (depth > 64) return true;
    if (v.type() == Type::String && v.as_string().size() > 1 && v.as_string()[0] == '$' && v.as_string()[1] >= '0' && v.as_string()[1] <= '9') {
        const std::string text = v.as_string();
        const std::size_t dot = text.find('.');
        const std::string index = text.substr(1, dot == std::string::npos ? std::string::npos : dot - 1);
        std::size_t k = 0;
        if (!small_index(index, k)) return true;
        if (k >= results.size()) { error = text + ": operation " + index + " has not run yet"; return false; }
        const Value& r = results[k];
        if (dot == std::string::npos) {
            const Value* id = r.find("id");
            if (id == nullptr) { error = text + ": operation " + index + " made no id"; return false; }
            v = *id;
            return true;
        }
        const std::string rest = text.substr(dot + 1);
        if (rest == "fragment") {
            const Value* f = r.find("fragment");
            if (f == nullptr) { error = text + ": operation " + index + " made no fragment"; return false; }
            v = *f;
            return true;
        }
        const Value* ids = r.find("ids");
        std::size_t i = 0;
        if (!small_index(rest, i) || ids == nullptr || i >= ids->as_array().size()) { error = text + ": operation " + index + " made no such id"; return false; }
        v = ids->as_array()[i];
        return true;
    }
    if (v.type() == Type::Array)
        for (Value& e : v.as_array()) if (!substitute(e, results, error, depth + 1)) return false;
    if (v.type() == Type::Object)
        for (auto& [k, e] : v.as_object()) if (!substitute(e, results, error, depth + 1)) return false;
    return true;
}

bool apply_one(Graph& g, const Value& op, Value& result, std::string& error, int depth, const SubgraphResolver* subgraphs) {
    result = Value(Object{});
    if (op.type() != Type::Object) { error = "an operation is an object with op"; return false; }
    std::string name, a, b, c;
    if (!arg_string(op, "op", name, error)) return false;
    double x = 0, y = 0;
    int index = -1;
    std::string id;
    auto made = [&](bool ok) {
        if (ok) result.set("id", Value(id));
        return ok;
    };
    if (name == "add_context") {
        if (!arg_string(op, "kind", a, error) || !arg_number(op, "x", x, error, false) || !arg_number(op, "y", y, error, false)) return false;
        return made(add_context(g, a, static_cast<float>(x), static_cast<float>(y), arg_value(op, "settings"), id, error));
    }
    if (name == "add_block") {
        if (!arg_string(op, "context", a, error) || !arg_string(op, "kind", b, error) || !arg_int(op, "index", index, error, false)) return false;
        return made(add_block(g, a, b, index, arg_value(op, "settings"), id, error));
    }
    if (name == "move_block") {
        if (!arg_string(op, "block", a, error) || !arg_string(op, "context", b, error) || !arg_int(op, "index", index, error, false)) return false;
        return move_block(g, a, b, index, error);
    }
    if (name == "add_node") {
        if (!arg_string(op, "kind", a, error) || !arg_number(op, "x", x, error, false) || !arg_number(op, "y", y, error, false)) return false;
        return made(add_node(g, a, static_cast<float>(x), static_cast<float>(y), arg_value(op, "settings"), id, error));
    }
    if (name == "remove_node") return arg_string(op, "node", a, error) && remove_node(g, a, error);
    if (name == "move_node") return arg_string(op, "node", a, error) && arg_number(op, "x", x, error) && arg_number(op, "y", y, error) && move_node(g, a, static_cast<float>(x), static_cast<float>(y), error);
    if (name == "move_nodes") {
        std::vector<std::string> ids;
        return arg_ids(op, "nodes", ids, error) && arg_number(op, "dx", x, error) && arg_number(op, "dy", y, error) && move_nodes(g, ids, static_cast<float>(x), static_cast<float>(y), error);
    }
    if (name == "set_group") return arg_string(op, "node", a, error) && arg_string(op, "group", b, error) && set_group(g, a, b, error);
    if (name == "connect") {
        PortRef from, to;
        return arg_ref(op, "from", from, error) && arg_ref(op, "to", to, error) && connect(g, from, to, error, subgraphs);
    }
    if (name == "disconnect") {
        PortRef to;
        return arg_ref(op, "to", to, error) && disconnect(g, to, error);
    }
    if (name == "connect_flow" || name == "disconnect_flow") {
        int fs = 0, ts = 0;
        if (!arg_slot(op, "from", a, fs, error) || !arg_slot(op, "to", b, ts, error)) return false;
        return name == "connect_flow" ? connect_flow(g, a, fs, b, ts, error) : disconnect_flow(g, a, fs, b, ts, error);
    }
    if (name == "set_input") return arg_string(op, "node", a, error) && arg_string(op, "port", b, error) && set_input(g, a, b, arg_value(op, "value"), error, subgraphs);
    if (name == "set_setting") return arg_string(op, "node", a, error) && arg_string(op, "key", b, error) && set_setting(g, a, b, arg_value(op, "value"), error, subgraphs);
    if (name == "add_property") {
        if (!arg_string(op, "type", a, error) || !arg_string(op, "name", b, error)) return false;
        return made(add_property(g, a, b, id, error));
    }
    if (name == "remove_property") return arg_string(op, "property", a, error) && remove_property(g, a, error);
    if (name == "set_property") return arg_string(op, "property", a, error) && arg_string(op, "field", b, error) && set_property(g, a, b, arg_value(op, "value"), error);
    if (name == "move_property") return arg_string(op, "property", a, error) && arg_int(op, "index", index, error) && move_property(g, a, index, error);
    if (name == "add_attribute") return arg_string(op, "name", a, error) && arg_string(op, "type", b, error) && add_attribute(g, a, b, error);
    if (name == "remove_attribute") return arg_string(op, "name", a, error) && remove_attribute(g, a, error);
    if (name == "set_tier") return arg_string(op, "row", a, error) && arg_string(op, "node", b, error) && arg_string(op, "key", c, error) && set_tier(g, a, b, c, arg_value(op, "value"), error);
    if (name == "set_name") {
        if (!arg_string(op, "name", a, error)) return false;
        if (a.size() > kMaxNameBytes) { error = "set_name: at most 256 bytes"; return false; }
        g.name = a;
        return true;
    }
    if (name == "copy_nodes") {
        std::vector<std::string> ids;
        Value fragment;
        if (!arg_ids(op, "nodes", ids, error) || !copy_nodes(g, ids, fragment, error)) return false;
        result.set("fragment", std::move(fragment));
        return true;
    }
    if (name == "paste" || name == "duplicate") {
        std::vector<std::string> made_ids;
        if (!arg_number(op, "dx", x, error, false) || !arg_number(op, "dy", y, error, false)) return false;
        bool ok = false;
        if (name == "paste") {
            const Value* f = op.find("fragment");
            if (f == nullptr) { error = "fragment missing"; return false; }
            if (!arg_string(op, "context", a, error, false)) return false;
            ok = paste(g, *f, static_cast<float>(x), static_cast<float>(y), a, made_ids, error);
        } else {
            std::vector<std::string> ids;
            ok = arg_ids(op, "nodes", ids, error) && duplicate(g, ids, static_cast<float>(x), static_cast<float>(y), made_ids, error);
        }
        if (ok) result.set("ids", ids_json(made_ids));
        return ok;
    }
    if (name == "batch") {
        const Value* ops = op.find("ops");
        if (ops == nullptr || ops->type() != Type::Array) { error = "ops: an array of operations"; return false; }
        if (depth > 0) { error = "batch: a batch holds no batch"; return false; }
        Graph copy = g;
        std::vector<Value> results;
        for (std::size_t i = 0; i < ops->as_array().size(); ++i) {
            Value step = ops->as_array()[i];
            Value r;
            if (!substitute(step, results, error) || !apply_one(copy, step, r, error, depth + 1, subgraphs)) { error = "batch operation " + std::to_string(i) + ": " + error; return false; }
            results.push_back(std::move(r));
        }
        g = std::move(copy);
        Array list(results.begin(), results.end());
        result.set("results", Value(std::move(list)));
        return true;
    }
    error = "unknown operation '" + name + "'";
    return false;
}
}  // namespace

std::span<const EditOp> edit_ops() noexcept { return kOps; }

bool apply_edit(Graph& g, const Value& op, Value& result, std::string& error, const SubgraphResolver* subgraphs) { return apply_one(g, op, result, error, 0, subgraphs); }

}  // namespace jage::vfx::graph
