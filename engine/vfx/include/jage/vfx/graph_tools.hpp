#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Edit operations on a VFX graph document, shared by the editor panel, the CLI and MCP twins (manual chapter 49, "Editing").
// Each returns false with a named reason and leaves the graph unchanged; a successful edit leaves it canonical and valid by from_json.
namespace jage::vfx::graph {

// An empty effect (or sub-graph) document.
[[nodiscard]] Graph new_graph(std::string_view name, GraphKind kind = GraphKind::Effect);

[[nodiscard]] bool add_context(Graph& g, std::string_view kind, float x, float y, const core::json::Value& settings, std::string& id, std::string& error);
// A block into a context's list at `index` (-1: the end).
[[nodiscard]] bool add_block(Graph& g, std::string_view context, std::string_view kind, int index, const core::json::Value& settings, std::string& id, std::string& error);
// A block to `index` of a context's list (the same or another context that takes its kind; -1: the end).
[[nodiscard]] bool move_block(Graph& g, std::string_view block, std::string_view context, int index, std::string& error);
// An operator node.
[[nodiscard]] bool add_node(Graph& g, std::string_view kind, float x, float y, const core::json::Value& settings, std::string& id, std::string& error);
// Any node with its edges, flow edges and tier overrides; a context takes its blocks.
[[nodiscard]] bool remove_node(Graph& g, std::string_view id, std::string& error);
[[nodiscard]] bool move_node(Graph& g, std::string_view id, float x, float y, std::string& error);
// Several nodes by one offset, one edit (a drag of a selection).
[[nodiscard]] bool move_nodes(Graph& g, std::span<const std::string> ids, float dx, float dy, std::string& error);
[[nodiscard]] bool set_group(Graph& g, std::string_view id, std::string_view group, std::string& error);
// A data edge by port keys: a whole-port edge replaces every edge into the input, a field edge the whole one and its field's.
// Refused across types that do not convert, for missing ports and fields and for cycles; `subgraphs` resolves sub-graph ports.
[[nodiscard]] bool connect(Graph& g, const PortRef& from, const PortRef& to, std::string& error, const SubgraphResolver* subgraphs = nullptr);
[[nodiscard]] bool disconnect(Graph& g, const PortRef& to, std::string& error);
// A flow edge, checked against the flow rules (manual 49, "Contexts and flow rules").
[[nodiscard]] bool connect_flow(Graph& g, std::string_view from, int from_slot, std::string_view to, int to_slot, std::string& error);
[[nodiscard]] bool disconnect_flow(Graph& g, std::string_view from, int from_slot, std::string_view to, int to_slot, std::string& error);
// An unconnected input's value by port key (port_value_from_json's form); null or the port default removes the stored value.
[[nodiscard]] bool set_input(Graph& g, std::string_view node, std::string_view port, const core::json::Value& value, std::string& error, const SubgraphResolver* subgraphs = nullptr);
// A setting; null removes it. Inputs and edges keep their port by key; those whose key the new settings no longer have, or whose
// type no longer fits, are dropped.
[[nodiscard]] bool set_setting(Graph& g, std::string_view node, std::string_view key, const core::json::Value& value, std::string& error, const SubgraphResolver* subgraphs = nullptr);
[[nodiscard]] bool add_property(Graph& g, std::string_view type, std::string_view name, std::string& id, std::string& error);
// Refused while a Property operator reads it.
[[nodiscard]] bool remove_property(Graph& g, std::string_view id_or_name, std::string& error);
// Fields: name, value, range ([min, max] or null), hdr, exposed, category.
[[nodiscard]] bool set_property(Graph& g, std::string_view id_or_name, std::string_view field, const core::json::Value& value, std::string& error);
// A property to `index` of the blackboard.
[[nodiscard]] bool move_property(Graph& g, std::string_view id_or_name, int index, std::string& error);
[[nodiscard]] bool add_attribute(Graph& g, std::string_view name, std::string_view type, std::string& error);
// Refused while a node names it.
[[nodiscard]] bool remove_attribute(Graph& g, std::string_view name, std::string& error);
// A budget row's override of a system (its Initialize) or an output; null removes the key.
[[nodiscard]] bool set_tier(Graph& g, std::string_view row, std::string_view node, std::string_view key, const core::json::Value& value, std::string& error);

// A fragment (manual 49, "Copy, paste and duplicate") holds the nodes (a context with its blocks), the edges and flow among them,
// the properties their Property operators read and the custom attributes they name.
[[nodiscard]] bool copy_nodes(const Graph& g, std::span<const std::string> ids, core::json::Value& fragment, std::string& error);
// New ids in the fragment's node order, moved by (dx, dy); loose blocks go into `context` (empty: the one they came from).
// Properties map by name and attributes must exist with their type, else the paste is refused by name.
[[nodiscard]] bool paste(Graph& g, const core::json::Value& fragment, float dx, float dy, std::string_view context, std::vector<std::string>& ids, std::string& error);
[[nodiscard]] bool duplicate(Graph& g, std::span<const std::string> ids, float dx, float dy, std::vector<std::string>& made, std::string& error);

// One operation as JSON: {"op": "<name>", <arguments>}; `result` holds what it made ({"id": ...}, {"ids": [...]}, {"fragment": ...}).
// Inside a batch, "$k" names the id operation k made, "$k.i" the i-th of its ids and "$k.fragment" its fragment.
struct EditOp {
    std::string_view name;
    std::string_view arguments;  // "kind x y settings?": the argument keys, ? for optional ones
    std::string_view summary;
};
[[nodiscard]] std::span<const EditOp> edit_ops() noexcept;
[[nodiscard]] bool apply_edit(Graph& g, const core::json::Value& op, core::json::Value& result, std::string& error, const SubgraphResolver* subgraphs = nullptr);

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
