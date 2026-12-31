#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/vfx/components.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The VFX graph document "jage-vfxgraph" (manual chapter 49): contexts, blocks and operators in deterministic JSON.
namespace jage::vfx::graph {

inline constexpr std::string_view kFormat = "jage-vfxgraph";
inline constexpr std::int64_t kVersion = 4;  // 4: six-way smoke lighting on outputs

// The limits check enforces on every document, read or edited (manual 49, "Limits").
inline constexpr std::size_t kMaxNodes = 65536, kMaxEdges = 262144, kMaxProperties = 1024, kMaxAttributes = 256;
inline constexpr std::size_t kMaxNameBytes = 256, kMaxPropertyText = 128, kMaxGroupBytes = 256, kMaxKindBytes = 64;

// A port's value type; Dynamic ports take the type the compiler resolves from their links.
enum class PortType : std::uint8_t {
    Float, Int, Uint, Bool, Vector2, Vector3, Vector4, Color, Position, Direction, Vector, Matrix4,
    Curve, Gradient, Texture2D, Texture3D, Cubemap, Mesh, PointCache,
    Sphere, Box, OrientedBox, Cone, Torus, Line, Plane, Circle, Dynamic
};
[[nodiscard]] std::string_view port_type_name(PortType t) noexcept;  // "float", "vector3", "oriented_box", ...
[[nodiscard]] bool port_type_from_name(std::string_view name, PortType& out) noexcept;
// Numbers a value of the type holds: 1 to 4 for scalars and vectors, 3 for the spaced types, 16 for matrix4, the field count of a shape; 0 otherwise.
[[nodiscard]] std::uint32_t component_count(PortType t) noexcept;
[[nodiscard]] bool is_numeric(PortType t) noexcept;  // Float to Matrix4
[[nodiscard]] bool is_spaced(PortType t) noexcept;   // Position, Direction, Vector
[[nodiscard]] bool is_shape(PortType t) noexcept;    // Sphere to Circle
[[nodiscard]] bool is_asset(PortType t) noexcept;    // Texture2D to PointCache
// Whether a link from an output of type `from` may feed an input of type `to` (conversions the compiler inserts).
[[nodiscard]] bool convertible(PortType from, PortType to) noexcept;
// A shape's fields (sub-ports) in order, empty for other types; a vector's fields are its components.
struct ShapeField {
    std::string_view name;
    PortType type = PortType::Float;
};
[[nodiscard]] std::vector<ShapeField> port_fields(PortType t);

// The space a spaced value is written in; None takes the system's space.
enum class Space : std::uint8_t { None, Local, World, View };
[[nodiscard]] std::string_view space_name(Space s) noexcept;
[[nodiscard]] bool space_from_name(std::string_view name, Space& out) noexcept;

struct GradientKeys {
    std::vector<ColorKey> colors;          // time and linear colour, at most kGradientKeys
    std::vector<ParticleAlphaKey> alphas;  // at most kGradientKeys
    bool stepped = false;
};

// An unconnected input's value, or a property's default. It describes itself, so a node of an unknown kind keeps its values.
enum class ValueForm : std::uint8_t { Numbers, Curve, Gradient, Asset };
struct PortValue {
    ValueForm form = ValueForm::Numbers;
    std::vector<double> numbers;   // integers exact, others the shortest text of a float; matrices row-major
    Space space = Space::None;
    std::vector<CurveKey> curve;   // at most kMaxCurveKeys, times ascending
    GradientKeys gradient;
    std::string asset;             // a 16-hex asset id or a path inside the graph's folder, empty for none
};
inline constexpr std::size_t kMaxCurveKeys = 64;
inline constexpr std::size_t kMaxNumbers = 16;

struct Node {
    std::string id;     // stable across saves; "n<number>" for new ones
    std::string kind;   // a library kind; an unknown kind stays in the document and validate reports it
    float x = 0, y = 0;
    core::json::Value settings = core::json::Value(core::json::Object{});  // keys sorted, numbers canonical
    std::map<std::string, PortValue> inputs;  // by port key: unconnected inputs that differ from the port default
    std::string group;
    [[nodiscard]] std::string setting(std::string_view key, std::string_view fallback = {}) const;
    [[nodiscard]] double setting_number(std::string_view key, double fallback = 0) const;
    [[nodiscard]] bool setting_flag(std::string_view key, bool fallback = false) const;
};

// A port by its stable key (manual 49, "Port keys"); a field index addresses a vector component or a shape field (-1: the whole port).
struct PortRef {
    std::string node;
    std::string port;
    int field = -1;
    bool operator==(const PortRef&) const = default;
};
struct Edge {
    PortRef from, to;
    bool operator==(const Edge&) const = default;
};
// A flow edge: from a context's flow output (or a trigger block's GPU event output) into a context's flow input.
struct FlowEdge {
    std::string from_node;
    int from_slot = 0;
    std::string to_node;
    int to_slot = 0;
    bool operator==(const FlowEdge&) const = default;
};
// A context node and its blocks in execution order.
struct Context {
    std::string node;
    std::vector<std::string> blocks;
};

enum class PropertyType : std::uint8_t { Float, Int, Uint, Bool, Vector2, Vector3, Vector4, Color, Texture2D, Texture3D, Cubemap, Mesh, Curve, Gradient, PointCache };
[[nodiscard]] std::string_view property_type_name(PropertyType t) noexcept;
[[nodiscard]] bool property_type_from_name(std::string_view name, PropertyType& out) noexcept;
[[nodiscard]] PortType property_port_type(PropertyType t) noexcept;

struct Property {
    std::string id;       // stable; Property operators name it in their "property" setting
    std::string name;     // the name C# and the Inspector set it by; unique
    PropertyType type = PropertyType::Float;
    PortValue value;      // the default
    bool has_range = false;
    double range_min = 0, range_max = 1;
    bool hdr = false;     // colour
    bool exposed = true;
    std::string category;
};

enum class AttributeType : std::uint8_t { Float, Int, Uint, Bool, Vector2, Vector3, Vector4 };
[[nodiscard]] std::string_view attribute_type_name(AttributeType t) noexcept;
[[nodiscard]] bool attribute_type_from_name(std::string_view name, AttributeType& out) noexcept;
[[nodiscard]] PortType attribute_port_type(AttributeType t) noexcept;
struct CustomAttribute {
    std::string name;
    AttributeType type = AttributeType::Float;
};

// A budget row's override of one system (its Initialize node) or one output (manual 49, "Tiers").
struct TierOverride {
    std::string row;   // desktop, low, mobile, web
    std::string node;
    core::json::Value settings = core::json::Value(core::json::Object{});
};

enum class GraphKind : std::uint8_t { Effect, Operator, Block };  // an effect, or a sub-graph of either kind

struct Graph {
    std::string name;
    GraphKind kind = GraphKind::Effect;
    std::vector<Property> properties;        // blackboard order
    std::vector<CustomAttribute> attributes; // sorted by name
    std::vector<Node> nodes;                 // sorted by id
    std::vector<Context> contexts;           // sorted by node id
    std::vector<Edge> edges;                 // sorted by target
    std::vector<FlowEdge> flow;              // sorted
    std::vector<TierOverride> tiers;         // sorted by row, node
    std::uint64_t next_id = 1;

    [[nodiscard]] Node* find_node(std::string_view id) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Node* find_node(std::string_view id) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] Context* find_context(std::string_view node) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Context* find_context(std::string_view node) const noexcept JAGE_LIFETIMEBOUND;
    // the context whose block list holds `block`, nullptr when none
    [[nodiscard]] const Context* context_of(std::string_view block) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Property* find_property(std::string_view id_or_name) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] Property* find_property(std::string_view id_or_name) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const CustomAttribute* find_attribute(std::string_view name) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Edge* input_edge(std::string_view node, std::string_view port, int field = -1) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::string new_node_id();

    // Equal graphs write equal bytes; from_json checks every reference and flow rule and names the first problem.
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
    [[nodiscard]] std::string write() const;
    void canonicalise();
};

namespace detail {
// from_json without check, for fragments the edit operations paste.
[[nodiscard]] bool parse_unchecked(const core::json::Value& v, Graph& out, std::string& error);
}  // namespace detail

// The checks of from_json on a graph in memory: ids, references, settings and values of known kinds, flow rules, no cycles.
[[nodiscard]] bool check(const Graph& g, std::string& error);

[[nodiscard]] bool load_graph(std::string_view path, Graph& out, std::string& error);
[[nodiscard]] bool save_graph(std::string_view path, const Graph& g, std::string& error);
// Reads a document's text; a document of an older version is upgraded in memory, a newer one refused with both numbers. `out` changes only on success.
[[nodiscard]] bool read_graph(std::string_view text, Graph& out, std::string& error);

// The canonical form of a number: integers within 2^53 exact, every other value the shortest text of the nearest float.
[[nodiscard]] double canonical_number(double v) noexcept;
// A JSON value with object keys sorted and numbers canonical; false on a non-finite number.
[[nodiscard]] bool canonical_json(const core::json::Value& in, core::json::Value& out);
// An asset reference: 16 lowercase hex digits, or a relative path inside the graph's folder.
[[nodiscard]] bool asset_reference_valid(std::string_view ref) noexcept;
// A port key: 1 to 64 letters, digits, _, - or .
[[nodiscard]] bool port_key_valid(std::string_view key) noexcept;
[[nodiscard]] core::json::Value port_value_json(const PortValue& v);
[[nodiscard]] bool port_value_from_json(const core::json::Value& v, PortValue& out, std::string& error);

// A particle system of the effect: its Initialize, its Update (empty when none), its outputs and what spawns it.
struct SystemInfo {
    std::string initialize;
    std::string update;
    std::vector<std::string> outputs;   // sorted
    std::vector<std::string> spawners;  // Spawn, Event and GPUEvent contexts feeding the Initialize, sorted
};
[[nodiscard]] std::vector<SystemInfo> systems(const Graph& g);

// Sub-graphs by reference ("graph" setting of a Subgraph or SubgraphBlock node); nullptr when unknown.
using SubgraphResolver = std::function<const Graph*(std::string_view reference)>;

enum class IssueKind : std::uint8_t { Error, Unsupported, NoCpuForm, Warning };
[[nodiscard]] std::string_view issue_kind_name(IssueKind k) noexcept;  // error, unsupported, no_cpu_form, warning
struct Issue {
    IssueKind kind = IssueKind::Error;
    std::string node;     // empty for the graph as a whole
    std::string message;
    std::string port;     // the input or output key the issue is about, empty when none
    int field = -1;
    std::string setting;  // the setting the issue is about, empty when none
};
struct ValidateOptions {
    std::string_view profile;        // a budget row or profile ("mobile", "web", ...): names nodes without a CPU form where the row has no GPU path
    const SubgraphResolver* subgraphs = nullptr;
};
// Every problem of a document: errors, unknown kinds, nodes without a CPU form, warnings; sorted by node, kind, message.
[[nodiscard]] std::vector<Issue> validate(const Graph& g, const ValidateOptions& options = {});
[[nodiscard]] bool has_errors(const std::vector<Issue>& issues) noexcept;  // an Error or an Unsupported
[[nodiscard]] core::json::Value issues_json(const std::vector<Issue>& issues);

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
