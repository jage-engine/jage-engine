#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The VFX graph's library: every context, block and operator kind and the standard attributes (manual chapter 49).
namespace jage::vfx::graph {

enum class NodeClass : std::uint8_t { Context, Block, Operator };
enum class ContextKind : std::uint8_t { Event, Spawn, GPUEvent, Initialize, Update, OutputQuad, OutputMesh, OutputStripQuad, OutputEvent, SubgraphBlocks, None };
[[nodiscard]] std::string_view context_kind_name(ContextKind k) noexcept;  // the kind's name: "Initialize", ...
[[nodiscard]] constexpr std::uint16_t context_bit(ContextKind k) noexcept { return static_cast<std::uint16_t>(1u << static_cast<unsigned>(k)); }
[[nodiscard]] constexpr bool is_output(ContextKind k) noexcept { return k == ContextKind::OutputQuad || k == ContextKind::OutputMesh || k == ContextKind::OutputStripQuad; }
inline constexpr std::uint16_t kOutputContexts = context_bit(ContextKind::OutputQuad) | context_bit(ContextKind::OutputMesh) | context_bit(ContextKind::OutputStripQuad);

// A port: `key` addresses it in inputs and edges and stays when settings add or remove other ports; `name` is what the canvas shows.
struct PortSpec {
    std::string key;
    std::string name;
    PortType type = PortType::Float;
    PortValue value;  // the default
};
enum class SettingKind : std::uint8_t { Enum, Number, Integer, Bool, Text, Attribute, Property, Asset };
struct SettingSpec {
    std::string name;
    SettingKind kind = SettingKind::Number;
    std::vector<std::string> choices;  // Enum
    core::json::Value value;           // the default (null: none)
};

struct NodeKind {
    std::string kind, title, category;
    NodeClass node_class = NodeClass::Operator;
    ContextKind context = ContextKind::None;  // contexts
    std::uint16_t contexts = 0;               // blocks: the contexts it may sit in (context_bit)
    std::vector<PortSpec> inputs, outputs;    // with the default settings
    std::vector<SettingSpec> settings;
    int flow_inputs = 0, flow_outputs = 0;    // contexts; a trigger block has one flow output (its GPU event)
    bool cpu_form = true;                     // false: the CPU form skips it (manual 49, "Validation")
    bool settings_shape_ports = false;        // its ports follow its settings (node_ports)
};
[[nodiscard]] std::span<const NodeKind> node_kinds();
[[nodiscard]] const PortSpec* find_port(const std::vector<PortSpec>& ports, std::string_view key) noexcept;
[[nodiscard]] const NodeKind* find_kind(std::string_view kind) noexcept;
[[nodiscard]] const SettingSpec* find_setting(const NodeKind& k, std::string_view name) noexcept;

// A standard attribute (manual 49, "The library").
struct AttributeInfo {
    std::string_view name;
    PortType type = PortType::Float;
    bool read_only = false;
    std::uint16_t readable_in = 0xffff;  // contexts that may read it (spawn values: Initialize only)
    std::span<const double> value;       // the value before any block writes it
};
[[nodiscard]] std::span<const AttributeInfo> standard_attributes() noexcept;
[[nodiscard]] const AttributeInfo* find_standard_attribute(std::string_view name) noexcept;
// A standard or a custom attribute's port type; false when the graph knows no such attribute.
[[nodiscard]] bool attribute_type(const Graph& g, std::string_view name, PortType& out) noexcept;

// A node's ports under its current settings (attribute blocks, Property and GetAttribute operators, sub-graphs and the
// Inline operator follow their settings). False with the reason for an unknown kind or an unresolved sub-graph.
struct NodePorts {
    std::vector<PortSpec> inputs, outputs;
};
[[nodiscard]] bool node_ports(const Graph& g, const Node& n, NodePorts& out, std::string& error, const SubgraphResolver* subgraphs = nullptr);

// The port rules of the kinds whose ports follow their settings: key, direction, type and the settings that make the port.
struct PortRule {
    std::string_view kind, key;
    bool output = false;
    std::string_view type;  // a port type, "attribute" (the attribute's type), "property", "setting type", "sub-graph"
    std::string_view when;  // "always" or settings such as "random=off source=slot"
};
[[nodiscard]] std::span<const PortRule> port_rules() noexcept;

// The settings a new node of the kind starts with, canonical.
[[nodiscard]] core::json::Value default_settings(const NodeKind& k);
// Checks a setting's value against the kind's spec; the error names the setting.
[[nodiscard]] bool setting_valid(const Graph& g, const NodeKind& k, std::string_view name, const core::json::Value& value, std::string& error);
// Checks an input value's form against a port type.
[[nodiscard]] bool value_fits(PortType type, const PortValue& v, std::string& error);

// The budget rows a tier override names (manual 31, "Budgets") and the keys each node kind takes there.
[[nodiscard]] std::span<const std::string_view> budget_rows() noexcept;
[[nodiscard]] bool row_has_gpu_path(std::string_view row_or_profile) noexcept;
[[nodiscard]] bool tier_setting_valid(ContextKind context, std::string_view key, const core::json::Value& value, std::string& error);

// The library as JSON: contexts, blocks, operators, attributes, port types (`jage vfxgraph nodes --json`).
[[nodiscard]] core::json::Value library_json();

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
