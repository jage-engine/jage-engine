#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"

// The shader graph asset, written as deterministic JSON ("jage-shadergraph").
namespace jage::shadergraph {

// A port's value type, plus the dynamic kinds a node resolves.
enum class ValueType : std::uint8_t {
    Float, Vector2, Vector3, Vector4, Boolean, Matrix2, Matrix3, Matrix4,
    Texture2D, Texture2DArray, Texture3D, Cubemap, SamplerState, Gradient, VirtualTexture, PropertyConnectionState,
    DynamicVector, DynamicMatrix, DynamicValue
};
[[nodiscard]] std::string_view value_type_name(ValueType t) noexcept;  // "float", "vector2", ..., "dynamic_value"
[[nodiscard]] bool value_type_from_name(std::string_view name, ValueType& out) noexcept;
[[nodiscard]] std::uint32_t channel_count(ValueType t) noexcept;       // 1 to 4 for vectors, 4/9/16 for matrices, 0 otherwise
[[nodiscard]] bool is_vector(ValueType t) noexcept;                     // Float to Vector4
[[nodiscard]] bool is_matrix(ValueType t) noexcept;
[[nodiscard]] bool is_dynamic(ValueType t) noexcept;
[[nodiscard]] ValueType vector_of(std::uint32_t channels) noexcept;    // 1 Float .. 4 Vector4

// A coordinate space (and the absolute world space of Position)
enum class Space : std::uint8_t { Object, View, World, Tangent, AbsoluteWorld };
[[nodiscard]] std::string_view space_name(Space s) noexcept;
[[nodiscard]] bool space_from_name(std::string_view name, Space& out) noexcept;
// The screen position modes (Screen Position node and slot)
enum class ScreenMode : std::uint8_t { Default, Raw, Center, Tiled, Pixel, Clip };
[[nodiscard]] std::string_view screen_mode_name(ScreenMode s) noexcept;
[[nodiscard]] bool screen_mode_from_name(std::string_view name, ScreenMode& out) noexcept;

// What an unconnected input reads: its value, or a mesh or camera input (a bound input).
enum class Binding : std::uint8_t { None, UV, Position, Normal, Tangent, Bitangent, ViewDirection, ScreenPosition, VertexColor };
// The default texture of an unconnected texture input or a texture property
enum class TextureDefault : std::uint8_t { White, Black, Grey, NormalMap, LinearGrey, Red };
[[nodiscard]] std::string_view texture_default_name(TextureDefault d) noexcept;
[[nodiscard]] bool texture_default_from_name(std::string_view name, TextureDefault& out) noexcept;
enum class StageMask : std::uint8_t { All = 3, Vertex = 1, Fragment = 2 };

// The value of an input port (its value plus the bound input's channel or space).
struct PortValue {
    std::array<float, 16> value{};  // a vector in the first channels, a matrix row-major
    std::uint8_t channel = 0;       // UV slots: the mesh UV channel
    Space space = Space::World;     // Position, Normal, Tangent, Bitangent, View Direction slots
    ScreenMode screen = ScreenMode::Default;
    std::string texture;            // texture slots: the default texture reference ("guid:<unity guid>", a path), empty for the slot's default
    bool operator==(const PortValue&) const = default;
};

// One node: `kind` names a library node, `settings` its own fields, `inputs` unconnected-port values.
struct Node {
    std::string id;           // stable across saves; "n<number>" for new ones
    std::string kind;         // "Multiply", "SampleTexture2D", "Block", "Property", "SubGraph", ...
    float x = 0, y = 0;       // canvas position
    core::json::Value settings = core::json::Value(core::json::Object{});
    std::map<int, PortValue> inputs;
    std::string group;        // canvas group title, empty when none
    [[nodiscard]] std::string setting(std::string_view key, std::string_view fallback = {}) const;
    [[nodiscard]] double setting_number(std::string_view key, double fallback = 0) const;
    [[nodiscard]] bool setting_flag(std::string_view key, bool fallback = false) const;
};

struct Edge {
    std::string from_node;
    int from_port = 0;
    std::string to_node;
    int to_port = 0;
    bool operator==(const Edge&) const = default;
};

// Blackboard properties: the kinds of material input a graph declares
enum class PropertyType : std::uint8_t { Float, Vector2, Vector3, Vector4, Color, Boolean, Texture2D, Texture2DArray, Texture3D, Cubemap, Matrix2, Matrix3, Matrix4, SamplerState, Gradient, VirtualTexture };
[[nodiscard]] std::string_view property_type_name(PropertyType t) noexcept;
[[nodiscard]] bool property_type_from_name(std::string_view name, PropertyType& out) noexcept;
[[nodiscard]] ValueType property_value_type(PropertyType t) noexcept;
enum class FloatMode : std::uint8_t { Default, Slider, Integer, Enum };
// Where a property is declared; JAGE keeps every material property in the material's property block.
enum class Declaration : std::uint8_t { DoNotDeclare, Global, PerMaterial, HybridPerInstance };
enum class SamplerFilter : std::uint8_t { Linear, Point, Trilinear };
enum class SamplerWrap : std::uint8_t { Repeat, Clamp, Mirror, MirrorOnce };

struct Property {
    std::string id;           // stable; Property nodes name it in their "property" setting
    std::string name;         // display name
    std::string reference;    // shader reference name: the material property name (_BaseColor)
    PropertyType type = PropertyType::Float;
    std::array<float, 16> value{};   // default value (vectors, colours, booleans as 0/1, matrices)
    FloatMode float_mode = FloatMode::Default;
    float range_min = 0, range_max = 1;
    bool hdr = false;                // colour: HDR colour mode
    std::string texture;             // default texture reference ("guid:<unity guid>", a path), empty: the default type
    TextureDefault texture_default = TextureDefault::White;
    bool use_tiling_offset = false;  // textures: the material's _ST tiling and offset apply
    bool exposed = true;             // shown in the material inspector
    Declaration declaration = Declaration::PerMaterial;
    std::uint32_t array_length = 0;  // a Global Vector4 of that many values; 0: one value
    SamplerFilter filter = SamplerFilter::Linear;  // sampler state properties
    SamplerWrap wrap = SamplerWrap::Repeat;
    std::string category;            // blackboard category name
    bool custom_binding = false;     // sub-graph properties: a custom binding, the input's connection state reaches Branch On Input Connection
    std::string custom_binding_label;  // the label of the unconnected input
    core::json::Value gradient;      // gradient properties: {"mode", "colors": [[r,g,b,time]...], "alphas": [[a,time]...]}
};

enum class KeywordKind : std::uint8_t { Boolean, Enum };
enum class KeywordDefinition : std::uint8_t { ShaderFeature, MultiCompile, Predefined, DynamicBranch };
enum class KeywordScope : std::uint8_t { Local, Global };
struct KeywordEntry { int id = 0; std::string name, reference; bool operator==(const KeywordEntry&) const = default; };
struct Keyword {
    std::string id;
    std::string name;
    std::string reference;    // _KEYWORD (boolean: the keyword, enum: the prefix of every entry's keyword)
    KeywordKind kind = KeywordKind::Boolean;
    KeywordDefinition definition = KeywordDefinition::ShaderFeature;
    KeywordScope scope = KeywordScope::Local;
    std::vector<KeywordEntry> entries;  // enum keywords
    int value = 0;            // the default: 0/1 for a boolean, the entry index for an enum
    bool exposed = true;
};
// Sub-graph dropdowns: a compile-time choice the parent graph sets per node
struct Dropdown {
    std::string id, name, reference;
    std::vector<KeywordEntry> entries;  // id: the Dropdown node's input port of the entry, name: its label
    int value = 0;
};

// The master stack's target (Lit or Unlit): the surface options.
enum class TargetMaterial : std::uint8_t { Lit, Unlit };
enum class Workflow : std::uint8_t { Specular = 0, Metallic = 1 };
enum class SurfaceType : std::uint8_t { Opaque = 0, Transparent = 1 };
enum class AlphaMode : std::uint8_t { Alpha = 0, Premultiply = 1, Additive = 2, Multiply = 3 };
enum class RenderFace : std::uint8_t { Both = 0, Back = 1, Front = 2 };  // its value is the cull mode
enum class ZWriteControl : std::uint8_t { Auto = 0, ForceEnabled = 1, ForceDisabled = 2 };
enum class ZTest : std::uint8_t { Disabled = 0, Never = 1, Less = 2, Equal = 3, LessEqual = 4, Greater = 5, NotEqual = 6, GreaterEqual = 7, Always = 8 };
enum class NormalSpace : std::uint8_t { Tangent = 0, Object = 1, World = 2 };
enum class ShadowReceiverPlane : std::uint8_t { Geometric, ShadingNormal };
enum class StencilCompare : std::uint8_t { Disabled = 0, Never = 1, Less = 2, Equal = 3, LessEqual = 4, Greater = 5, NotEqual = 6, GreaterEqual = 7, Always = 8 };
enum class StencilOp : std::uint8_t { Keep = 0, Zero = 1, Replace = 2, IncClamp = 3, DecClamp = 4, Invert = 5, IncWrap = 6, DecWrap = 7 };
enum class SubsurfaceMode : std::uint8_t { None = 0, Skin = 1, Transmission = 2, Leaf = 3 };
struct Target {
    TargetMaterial material = TargetMaterial::Lit;
    bool allow_material_override = false;  // the material carries the surface options (_Surface, _Blend, ...)
    SurfaceType surface = SurfaceType::Opaque;
    AlphaMode alpha_mode = AlphaMode::Alpha;
    RenderFace render_face = RenderFace::Front;
    bool alpha_clip = false;
    bool cast_shadows = true;
    bool depth_normals = true;  // false: the graph's materials stay out of the depth-normals prepass
    bool fog = true;           // Unlit: apply built-in mix_fog in the forward pass
    bool receive_shadows = true;
    ShadowReceiverPlane shadow_receiver_plane = ShadowReceiverPlane::Geometric;
    ZTest ztest = ZTest::LessEqual;
    ZWriteControl zwrite = ZWriteControl::Auto;
    Workflow workflow = Workflow::Metallic;    // Lit
    NormalSpace normal_space = NormalSpace::Tangent;  // Lit: the space of the fragment normal block
    bool clear_coat = false;                   // Lit: Complex Lit's coat (CoatMask, CoatSmoothness blocks)
    bool preserve_specular = true;             // Lit: _BlendModePreserveSpecular
    bool alpha_to_mask = false;
    StencilCompare stencil_compare = StencilCompare::Disabled;
    std::uint8_t stencil_ref = 0;
    std::uint8_t stencil_read_mask = 255;
    std::uint8_t stencil_write_mask = 255;
    StencilOp stencil_pass = StencilOp::Keep;
    StencilOp stencil_fail = StencilOp::Keep;
    StencilOp stencil_depth_fail = StencilOp::Keep;
    float gi_albedo = 0.5f;
    float fog_max = 1.0f;                      // Lit: maximum fog opacity in sg_forward_lit (0..1; 1 = uncapped)
    SubsurfaceMode subsurface = SubsurfaceMode::None;  // Lit: subsurface mode (none, skin, transmission, leaf)
    float translucency_distance = 0.0f;        // Lit, leaf: metres up to which light passes, fading over the last quarter; 0 everywhere
};

enum class GraphKind : std::uint8_t { Shader, SubGraph };

struct Graph {
    std::string name;
    GraphKind kind = GraphKind::Shader;
    std::string path;                  // display path in the shader menu
    std::string precision = "single";  // the graph's precision: single, switchable (a sub-graph follows its node), half; nodes may set "precision" (single, half, graph)
    Target target;
    std::vector<Property> properties;
    std::vector<Keyword> keywords;
    std::vector<Dropdown> dropdowns;
    std::vector<Node> nodes;
    std::vector<Edge> edges;
    std::vector<std::string> vertex_blocks, fragment_blocks;  // the master stack: Block node ids in stack order
    std::uint64_t next_id = 1;         // the next "n<number>" id of a node the editor adds

    [[nodiscard]] Node* find_node(std::string_view id) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Node* find_node(std::string_view id) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Property* find_property(std::string_view id_or_reference) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] Property* find_property(std::string_view id_or_reference) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Keyword* find_keyword(std::string_view id_or_reference) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Dropdown* find_dropdown(std::string_view id_or_reference) const noexcept JAGE_LIFETIMEBOUND;
    // the edge into an input port (one at most), nullptr when unconnected
    [[nodiscard]] const Edge* input_edge(std::string_view node, int port) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::string new_node_id();

    // Equal graphs write equal bytes; from_json names the first problem found.
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
    [[nodiscard]] std::string write() const;  // core::json::write(to_json())
    // Puts nodes, edges, properties and keywords into the canonical order (to_json does this on a copy).
    void canonicalise();
};

[[nodiscard]] bool load_graph(std::string_view path, Graph& out, std::string& error);
[[nodiscard]] std::uint64_t held_bytes(const Graph& g);  // the graph's heap, for a memory pool
[[nodiscard]] bool save_graph(std::string_view path, const Graph& g, std::string& error);

// A float written as the shortest decimal text that reads back as the same float.
[[nodiscard]] core::json::Value float_value(float f);
[[nodiscard]] std::string float_text(float f);  // the same text, for generated code ("1.0" style: always with a point or exponent)

}  // namespace jage::shadergraph
