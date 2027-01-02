#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/shadergraph/graph.hpp"

// The node library, with the slot ids and defaults graph files reference.
namespace jage::shadergraph {

struct PortDef {
    int id = 0;
    std::string name;             // display name
    std::string shader_name;      // the parameter name in the node function
    ValueType type = ValueType::Float;
    bool output = false;
    std::array<float, 16> value{};  // the default value of an input
    Binding binding = Binding::None;
    std::uint8_t channel = 0;     // UV binding: the mesh UV channel
    Space space = Space::World;   // Position, Normal, ... bindings
    ScreenMode screen = ScreenMode::Default;
    TextureDefault texture_default = TextureDefault::White;
    StageMask stage = StageMask::All;
    bool hidden = false;
    bool color = false;           // a colour slot in the default colour mode: the value is sRGB (sg_srgb_to_linear in a linear project)
    std::vector<std::string> labels;  // Vector1 slot labels, Boolean slots none
    bool footprint = false;  // a sub-graph result carries the size of its pixel in texels
};
// Port helpers: an input with a default vector, an output, a bound input.
[[nodiscard]] PortDef in_port(int id, std::string_view name, ValueType type, float x = 0, float y = 0, float z = 0, float w = 0);
[[nodiscard]] PortDef out_port(int id, std::string_view name, ValueType type);
[[nodiscard]] PortDef bound_port(int id, std::string_view name, ValueType type, Binding binding, Space space = Space::World, std::uint8_t channel = 0);

// What a generated shader needs from the renderer and the vertex inputs.
enum Requirement : std::uint32_t {
    kNeedsTime = 1u << 0,          // sg_time_parameters, sg_delta_time
    kNeedsSceneDepth = 1u << 1,    // the camera depth texture (the renderer's depth copy)
    kNeedsSceneColor = 1u << 2,    // the camera opaque texture (the renderer's opaque copy)
    kNeedsScreenPosition = 1u << 3,
    kNeedsFaceSign = 1u << 4,
    kNeedsInstanceId = 1u << 5,
    kNeedsVertexId = 1u << 6,
    kNeedsTextureArrays = 1u << 7,  // the gTexturesArray handle-table view (one more constant buffer in the low profile)
    kNeedsCubemaps = 1u << 8,
    kNeedsTexture3D = 1u << 9,
    kNeedsLighting = 1u << 10,     // main light, ambient, reflection probe nodes read the light lists
    kNeedsGlobals = 1u << 11,      // Global properties: the renderer's global table (gGraphGlobals, one more binding)
    kNeedsTerrainSurface = 1u << 12,  // TerrainSurface input node: CDLOD terrain surface evaluation
    kNeedsUv23 = 1u << 13,            // mesh UV channels 2 and 3 (TEXCOORD2/3 extra vertex stream)
    kNeedsTerrainSample = 1u << 14,   // TerrainSurfaceAtPosition node: terrain sample block and gTexturesArray
    kNeedsSkin = 1u << 15,            // Lit subsurface=skin target: eligible for forward-skin split pass
    kNeedsVegetation = 1u << 16,      // VegetationInstance node: the vegetation domain's instance values
    kNeedsShadowPositionUpdate = 1u << 17,  // frame inputs reach the mesh graph's vertex position
    kNeedsShadowAlphaUpdate = 1u << 18,     // frame inputs reach alpha or its cutoff, read only with alpha clipping
    kNeedsShadowPositionTexture = 1u << 19, // a texture sample reaches the mesh graph's vertex position
    kNeedsShadowAlphaTexture = 1u << 20,    // a texture sample reaches alpha or its cutoff
    kFlatColour = 1u << 21,                 // mesh colour carried by the vertex stage, with a single-probe forward form
    kCutsFragments = 1u << 22,              // a custom function discards fragments, with or without alpha clipping
    kMovesVertices = 1u << 23,              // an edge reaches the vertex position: the surface may stand elsewhere than its mesh
    kSharedShadowDepth = 1u << 24,          // no custom discard on the shadow path of a mesh graph
};

class NodeContext;

// A node function's slot: id, parameter name, type, default, binding, allowed stages and the sRGB colour flag.
struct FunctionSlot {
    int id = 0;
    std::string_view name;        // the parameter name
    ValueType type = ValueType::Float;
    bool output = false;
    Binding binding = Binding::None;
    Space space = Space::World;
    std::uint8_t channel = 0;
    ScreenMode screen = ScreenMode::Default;
    std::array<float, 4> value{};
    bool hidden = false;
    StageMask stage = StageMask::All;
    bool color = false;
};
// A node function (node_functions.cpp); `$vector` and `$matrix` in the body stand for the concrete dynamic types.
struct NodeFunction {
    std::string_view name;
    std::vector<FunctionSlot> slots;
    std::string_view body;
};
[[nodiscard]] const NodeFunction* find_node_function(std::string_view name) noexcept;
[[nodiscard]] std::span<const NodeFunction> node_functions() noexcept;
// The text of a node function for concrete dynamic types; `name` receives e.g. "sg_lerp_float3".
[[nodiscard]] std::string node_function_text(const NodeFunction& f, ValueType vector, ValueType matrix, std::string& name);
// A node function called by its generated name from custom function code, with its name and text.
struct NodeFunctionUse { std::string name, text; };
[[nodiscard]] std::vector<NodeFunctionUse> node_function_uses(std::string_view code);
// Custom code that names the runtime's time values (sg_time, sg_time_parameters, sg_sin_time, sg_cos_time).
[[nodiscard]] bool code_reads_time(std::string_view code) noexcept;
// What a function of custom code, or of a client's record of it, reads beside its arguments, through every function of the code it calls.
struct CodeReads {
    std::string frame;     // the first name not known to stay the same from frame to frame, empty: none
    std::string function;  // the function that reads it
    std::size_t line = 0;  // its line in the code, from 1; 0: the function is not in the code
    bool texture = false;  // a texture property by its name
    bool cuts = false;     // it discards
};
struct PropertySlot;
[[nodiscard]] CodeReads code_reads(std::string_view code, std::string_view function, std::span<const PropertySlot> slots);
// A record's lines for code_reads: what each function a node can name reads, before a graph's properties are known.
[[nodiscard]] std::string code_reads_record(std::string_view code);
// The runtime name of a noise hash in a saved Custom Function, or the word unchanged.
[[nodiscard]] std::string_view noise_hash_name(std::string_view name) noexcept;
// The runtime's functions such code may call and still rest.
[[nodiscard]] std::span<const std::string_view> still_functions() noexcept;
// A name custom function code reads a renderer resource by, with the requirement it stands for.
struct ResourceName { std::string_view name; std::uint32_t requirement; };
[[nodiscard]] std::span<const ResourceName> resource_names() noexcept;
// Whether custom function code, or the record a client holds of it (function_metadata), uses this name as a whole word.
[[nodiscard]] bool code_names(std::string_view code, std::string_view name);
inline constexpr std::string_view kFunctionRecord = "JAGEFN01 ";  // what such a record begins with
// A word as a record holds it: a blank and 16 hex digits.
[[nodiscard]] std::string word_digest(std::string_view word);

// Settings a kind reads, documented for the editor's node inspector and the generated docs.
struct SettingDef {
    std::string_view name;        // key in Node::settings
    std::string_view type;        // "enum", "bool", "number", "string", "property", "keyword", "subgraph", "json"
    std::string_view doc;
    std::string_view choices;     // enum: comma-separated values; the first is the default
};

struct NodeKind {
    std::string_view name;        // "Multiply": the kind as graph files name it
    std::string_view title;       // "Multiply": the title the editor shows
    std::string_view category;    // "Math/Basic"
    std::vector<PortDef> ports;   // static ports; `dynamic_ports` replaces them when set
    std::vector<PortDef> (*dynamic_ports)(const Node& node, const Graph& graph) = nullptr;
    void (*generate)(NodeContext& ctx) = nullptr;
    // Type resolution: nullptr is the dynamic slot rule (dynamic_vector_type, dynamic_matrix_type)
    void (*concretize)(NodeContext& ctx) = nullptr;
    std::vector<SettingDef> settings;
    StageMask stages = StageMask::All;  // where the node can run (Sample Texture 2D: fragment)
    std::uint32_t requirements = 0;
    std::string_view doc;         // one line: what the node computes
    // function kinds: the node function a node's settings select (nullptr: the only function)
    std::string_view (*select)(const Node& node) = nullptr;
    std::vector<std::string_view> functions;  // the node functions of the kind (NodeFunction names)
    // an output read as an expression instead of a variable (Time reads inputs.time_parameters.x): empty for the variable
    std::string (*variable)(const Node& node, int port) = nullptr;
};

// The registry: every kind, sorted by name.
[[nodiscard]] std::span<const NodeKind> node_kinds();
[[nodiscard]] const NodeKind* find_node_kind(std::string_view name);
// The ports of a node (static or from its settings).
[[nodiscard]] std::vector<PortDef> node_ports(const NodeKind& kind, const Node& node, const Graph& graph);

// The generation interface a kind sees (implemented by the code generator).
class NodeContext {
public:
    virtual ~NodeContext() = default;
    [[nodiscard]] virtual const Node& node() const = 0;
    [[nodiscard]] virtual const Graph& graph() const = 0;
    [[nodiscard]] virtual std::span<const PortDef> ports() const = 0;
    [[nodiscard]] virtual const PortDef* port(int id) const = 0;
    // the expression of an input: the connected output adapted to this port's concrete type, or its default
    [[nodiscard]] virtual std::string input(int port) = 0;
    [[nodiscard]] virtual bool connected(int port) const = 0;
    [[nodiscard]] virtual ValueType type(int port) const = 0;              // concrete type
    virtual void set_type(int port, ValueType t) = 0;                     // concretize: fix a port's type
    [[nodiscard]] virtual ValueType source_type(int port) const = 0;       // concretize: the connected output's type (Float when unconnected)
    [[nodiscard]] virtual std::string var(int port) const = 0;             // the output variable name (multiply_<id>_out)
    [[nodiscard]] virtual std::string node_name() const = 0;               // the node's own variable: <title>_<id>
    virtual void line(std::string_view text) = 0;                         // a body line
    virtual void function(std::string_view name, std::string_view text) = 0;  // provided once per name
    virtual void require(std::uint32_t requirements) = 0;
    virtual void sheet_sample(const std::string&, const std::string&) {}  // the texture object and the coordinates the sample reads
    virtual void issue(std::string message) = 0;                         // reported, generation continues with a default
    [[nodiscard]] virtual StageMask stage() const = 0;                    // the stage being generated
    [[nodiscard]] virtual bool shadow_pass() const { return false; }     // the lines are those a shadow map runs
    // the property node's property, the keyword node's keyword
    [[nodiscard]] virtual const Property* property() const = 0;
    [[nodiscard]] virtual const Keyword* keyword() const = 0;
    [[nodiscard]] virtual int keyword_value(const Keyword& k) const = 0;  // the variant's value of a keyword
    // a sub-graph node: generates the sub-graph's function and returns its name and output ports
    [[nodiscard]] virtual bool subgraph(std::string& function, std::vector<PortDef>& inputs, std::vector<PortDef>& outputs, std::string& error) = 0;
    // An implicit material property holding `texture` (Texture 2D Asset and twins); returns its reference.
    [[nodiscard]] virtual std::string texture_property(int port, PropertyType type, const std::string& texture, TextureDefault fallback) = 0;
    // An inline sampler state (Sampler State node: sg_sampler_<filter>_<wrap>): its reference.
    [[nodiscard]] virtual std::string sampler_state(SamplerFilter filter, SamplerWrap wrap) = 0;
    // The text of a Custom Function node's file ("guid:<unity guid>", a path), through the generator's resolver.
    [[nodiscard]] virtual bool read_include(const std::string& reference, std::string& text, std::string& error) = 0;
};

[[nodiscard]] std::string type_text(ValueType t);  // "float4", "float3x3", "SGTexture2D", ...
// A gradient document {mode, colors: [[r, g, b, time]], alphas: [[alpha, time]]} as the runtime's sg_gradient call (mode, counts, two key arrays of eight); nullptr or a gradient without keys is white with two opaque keys.
[[nodiscard]] std::string gradient_text(const core::json::Value* gradient);
[[nodiscard]] std::string dimension_text(ValueType t);  // the dimension suffix of a slot type: "4", "3x3", ""
// The slot default rule: the expression an unconnected input reads (its value, its binding, a colour in linear).
[[nodiscard]] std::string default_value_text(const PortDef& def, ValueType concrete, const PortValue* value);
// Dynamic slot rule: smallest connected width other than 1 (Float if none), smallest matrix (Matrix2 if none).
[[nodiscard]] ValueType dynamic_vector_type(std::span<const ValueType> inputs);
[[nodiscard]] ValueType dynamic_matrix_type(std::span<const ValueType> inputs);
// Output adaptation: narrowing truncates, widening pads with 0 and a final 1 for Vector4, scalars repeat.
[[nodiscard]] std::string adapt(std::string_view expression, ValueType from, ValueType to);

// The runtime's texture object of a property's statics, with tiling and offset when asked; no HDR decode vector.
[[nodiscard]] std::string texture_object(PropertyType type, const std::string& reference, bool tiling_offset);
// The references of a graph's texture properties (2D, array, 3D and cube), whose statics texture_object reads.
[[nodiscard]] std::vector<std::string> texture_references(const Graph& graph);
// A texture or sampler input as a variable: an expression is declared once as <node>_<port name>.
[[nodiscard]] std::string object_input(NodeContext& ctx, int port);
// A function kind's code: the selected node function (once per concrete type) and its call.
void generate_node_function(NodeContext& ctx, const NodeFunction& f);
// Spaces: 0 object, 1 view, 2 world, 3 tangent, 4 absolute world, 5 screen; type: 0 position, 1 direction, 2 normal.
void transform_statement(NodeContext& ctx, int from, int to, int type, bool normalize, int version, const std::string& in, const std::string& out);
[[nodiscard]] int transform_space_index(std::string_view name);  // "object", "view", "world", "tangent", "absolute_world", "screen"

// A custom interpolator block's slot among the vertex stack's custom blocks (-1 if none); `width` receives 1 to 4.
[[nodiscard]] int custom_interpolator_slot(const Graph& g, std::string_view name, int* width = nullptr);
[[nodiscard]] bool is_custom_block(const Node& block) noexcept;

// Registration of the library parts (library.cpp calls them once).
void add_input_nodes(std::vector<NodeKind>& kinds);
void add_math_nodes(std::vector<NodeKind>& kinds);
void add_artistic_nodes(std::vector<NodeKind>& kinds);
void add_channel_nodes(std::vector<NodeKind>& kinds);
void add_uv_nodes(std::vector<NodeKind>& kinds);
void add_procedural_nodes(std::vector<NodeKind>& kinds);
void add_utility_nodes(std::vector<NodeKind>& kinds);
void add_master_nodes(std::vector<NodeKind>& kinds);
// A kind whose code is one or more node functions (ports from the first function's slots).
[[nodiscard]] NodeKind function_kind(std::string_view name, std::string_view title, std::string_view category, std::vector<std::string_view> functions, std::string_view doc);

}  // namespace jage::shadergraph
