// source: own, manual 21 "Generated code"

// The shader graph code generator (manual chapter 21).
#include "jage/shadergraph/codegen.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <set>
#include <string_view>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::shadergraph {
namespace {

// an identifier from a name: letters, digits and underscores, spaces, dashes and dots as one underscore
std::string safe_name(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') out += c;
        else if (c == ' ' || c == '-' || c == '.') { if (!out.empty() && out.back() != '_') out += '_'; }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty() || (out[0] >= '0' && out[0] <= '9')) out = "_" + out;
    return out;
}
// a name in snake case: lower-case letters and digits, every other run of characters one underscore ("Sample Texture 2D": sample_texture_2d)
std::string snake_name(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool upper = c >= 'A' && c <= 'Z', alnum = upper || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alnum) { if (!out.empty() && out.back() != '_') out += '_'; continue; }
        // a capital after a lower-case letter starts a word ("NotConnected": not_connected)
        if (upper && i > 0 && s[i - 1] >= 'a' && s[i - 1] <= 'z' && !out.empty() && out.back() != '_') out += '_';
        out += upper ? static_cast<char>(c - 'A' + 'a') : c;
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? std::string("node") : out;
}
// a zero of a slot type (a missing source, a node outside its stage); objects zero every member
std::string zero_of(ValueType t) {
    if (t == ValueType::Float || t == ValueType::Boolean) return "0.0";
    if (t == ValueType::PropertyConnectionState) return "false";
    return "((" + type_text(t) + ")0)";
}
// an inline sampler state's implicit property: sg_sampler_<filter>_<wrap>
std::string sampler_name(SamplerFilter f, SamplerWrap w) {
    static const char* filters[] = {"linear", "point", "trilinear"};
    static const char* wraps[] = {"repeat", "clamp", "mirror", "mirror_once"};
    return std::string("sg_sampler_") + filters[static_cast<int>(f)] + "_" + wraps[static_cast<int>(w)];
}

struct BlockDef { std::string_view descriptor; std::string_view field; std::uint32_t bit; bool vertex; };
constexpr BlockDef kBlocks[] = {
    {"VertexDescription.Position", "position", kBlockPosition, true},
    {"VertexDescription.Normal", "normal", kBlockNormal, true},
    {"VertexDescription.Tangent", "tangent", kBlockTangent, true},
    {"SurfaceDescription.BaseColor", "base_color", kBlockBaseColor, false},
    {"SurfaceDescription.NormalTS", "normal_ts", kBlockNormalTS, false},
    {"SurfaceDescription.NormalOS", "normal_os", kBlockNormalOS, false},
    {"SurfaceDescription.NormalWS", "normal_ws", kBlockNormalWS, false},
    {"SurfaceDescription.Metallic", "metallic", kBlockMetallic, false},
    {"SurfaceDescription.Specular", "specular", kBlockSpecular, false},
    {"SurfaceDescription.Smoothness", "smoothness", kBlockSmoothness, false},
    {"SurfaceDescription.Occlusion", "occlusion", kBlockOcclusion, false},
    {"SurfaceDescription.Emission", "emission", kBlockEmission, false},
    {"SurfaceDescription.Alpha", "alpha", kBlockAlpha, false},
    {"SurfaceDescription.AlphaClipThreshold", "alpha_clip_threshold", kBlockAlphaClipThreshold, false},
    {"SurfaceDescription.CoatMask", "coat_mask", kBlockCoatMask, false},
    {"SurfaceDescription.CoatSmoothness", "coat_smoothness", kBlockCoatSmoothness, false},
    {"SurfaceDescription.Thickness", "thickness", kBlockThickness, false},
    {"SurfaceDescription.Translucency", "translucency", kBlockTranslucency, false},
    {"SurfaceDescription.Puddle", "puddle", kBlockPuddle, false},
};
const BlockDef* find_block(std::string_view d) { for (const BlockDef& b : kBlocks) if (b.descriptor == d) return &b; return nullptr; }

// The domains whose casters may rest in a kept shadow tile: their shadow stages run on a mesh the engine places.
constexpr bool casters_rest(ShaderDomain d) noexcept { return d == ShaderDomain::Mesh || d == ShaderDomain::Vegetation; }

// A sub-graph's outputs name their input properties until a call supplies their values.
struct ShadowInputs {
    bool frame = false, texture = false, normal = false, tangent = false;
    bool coordinates = false;
    bool clock = false;  // a value of the frame whose last one is known: the time, a global
    std::set<std::string> parameters;
    std::set<std::string> drawn;     // parameters that reach the picture alone
    std::set<std::string> textures;  // the property slots of the textures it reads
    std::set<std::string> footprints;
    std::string why;                 // what reads the frame

    std::string footprint() const {
        std::string result;
        for (const std::string& f : footprints) result = result.empty() ? f : "max(" + result + ", " + f + ")";
        return result;
    }

    void merge(const ShadowInputs& other) {
        if (!frame) why = other.why;
        frame |= other.frame;
        clock |= other.clock;
        texture |= other.texture;
        coordinates |= other.coordinates;
        normal |= other.normal;
        tangent |= other.tangent;
        parameters.insert(other.parameters.begin(), other.parameters.end());
        drawn.insert(other.drawn.begin(), other.drawn.end());
        textures.insert(other.textures.begin(), other.textures.end());
        footprints.insert(other.footprints.begin(), other.footprints.end());
    }
    // what only the picture reads: its last frame, its textures and how wide they are drawn
    void draw(const ShadowInputs& picture) {
        clock |= picture.clock;
        textures.insert(picture.textures.begin(), picture.textures.end());
        footprints.insert(picture.footprints.begin(), picture.footprints.end());
        drawn.insert(picture.drawn.begin(), picture.drawn.end());
        drawn.insert(picture.parameters.begin(), picture.parameters.end());
    }
    void bind(Binding binding, Space space) {
        coordinates |= binding == Binding::UV || binding == Binding::Position;
        frame |= binding == Binding::ViewDirection || binding == Binding::ScreenPosition || space == Space::View;
        if (space == Space::Tangent) return;
        normal |= binding == Binding::Normal || binding == Binding::Bitangent;
        tangent |= binding == Binding::Tangent || binding == Binding::Bitangent;
    }
};

bool is_texture(ValueType t) noexcept {
    return t == ValueType::Texture2D || t == ValueType::Texture2DArray || t == ValueType::Texture3D || t == ValueType::Cubemap || t == ValueType::VirtualTexture;
}

struct NodeInfo {
    const Node* node = nullptr;
    const NodeKind* kind = nullptr;
    std::vector<PortDef> ports;
    std::map<int, ValueType> types;
    std::map<int, ShadowInputs> shadow;
    std::string var_prefix;   // <title>_<id>
};

struct Shared {
    std::vector<std::pair<std::string, std::string>> functions;
    std::set<std::string> function_names;
    std::set<std::string> split_functions;       // of sub-graphs that give the shadow something else than the picture
    GeneratedShader* out = nullptr;
    const GenerateOptions* options = nullptr;
    std::map<std::string, int> keyword_values;   // reference -> value of the variant
    std::vector<std::string> keyword_order;
    std::map<std::string, std::map<int, ShadowInputs>> shadow_outputs;
    std::set<std::string> unsupported;
    bool fragment_discard = false;
    int depth = 0;                               // sub-graph nesting (capped at 16)
    std::vector<std::string> active_subgraphs;
};

class Generator;

class Ctx final : public NodeContext {
public:
    Ctx(Generator& g, NodeInfo& n, StageMask stage, std::vector<std::string>* body, bool shadow = false) : g_(g), n_(n), stage_(stage), body_(body), shadow_(shadow) {}
    const Node& node() const override { return *n_.node; }
    const Graph& graph() const override;
    std::span<const PortDef> ports() const override { return n_.ports; }
    const PortDef* port(int id) const override { for (const PortDef& p : n_.ports) if (p.id == id) return &p; return nullptr; }
    std::string input(int port) override;
    bool connected(int port) const override;
    ValueType type(int port) const override { const auto it = n_.types.find(port); if (it != n_.types.end()) return it->second; const PortDef* p = this->port(port); return p != nullptr ? p->type : ValueType::Float; }
    void set_type(int port, ValueType t) override { n_.types[port] = t; }
    ValueType source_type(int port) const override;
    std::string var(int port) const override;
    std::string node_name() const override { return n_.var_prefix; }
    void line(std::string_view text) override { if (body_ != nullptr) body_->push_back(std::string(text)); }
    void function(std::string_view name, std::string_view text) override;
    void require(std::uint32_t r) override;
    std::string footprint;
    bool split = false;  // the shadow gets something else from this node than the picture
    bool shadow_pass() const override { return shadow_; }
    void sheet_sample(const std::string& texture, const std::string& uv) override {
        if (stage_ == StageMask::Fragment) footprint = "sg_sheet_footprint(" + uv + ", " + texture + ".texel_size.zw)";
    }
    void issue(std::string message) override;
    StageMask stage() const override { return stage_; }
    const Property* property() const override;
    const Keyword* keyword() const override;
    int keyword_value(const Keyword& k) const override;
    bool subgraph(std::string& function, std::vector<PortDef>& inputs, std::vector<PortDef>& outputs, std::string& error) override;
    std::string texture_property(int port, PropertyType type, const std::string& texture, TextureDefault fallback) override;
    std::string sampler_state(SamplerFilter filter, SamplerWrap wrap) override;
    bool read_include(const std::string& reference, std::string& text, std::string& error) override;
private:
    Generator& g_;
    NodeInfo& n_;
    StageMask stage_;
    std::vector<std::string>* body_;
    bool shadow_;
};

class Generator {
public:
    Generator(const Graph& graph, Shared& shared, bool root, std::string instance) : graph_(graph), shared_(shared), root_(root), instance_(std::move(instance)) {}
    const Graph& graph_;
    Shared& shared_;
    bool root_;
    std::string instance_;    // sub-graphs: the parent node path that names their implicit properties
    std::map<std::string, NodeInfo> nodes_;
    std::vector<std::string> order_;
    std::vector<PropertySlot>* layout_ = nullptr;  // the root's property block
    std::uint32_t* slots_ = nullptr;
    std::map<std::string, std::string> implicit_;   // "<node>:<port>" -> the implicit property's reference
    std::map<std::string, std::string> subgraph_params_;  // sub-graphs: property id -> parameter name
    bool failed_ = false;
    ShadowInputs varying_[4], normal_, tangent_;
    bool sample_cutout_ = false;
    std::string cutout_body_;
    std::vector<std::string> cast_body_;  // the stage's lines as the shadow runs them
    std::set<std::string> split_;         // the ShadowPassSwitch nodes whose two inputs differ
    bool splits_ = false;                 // one of them, or a sub-graph with one
    bool shadow_ = false;                 // a sub-graph's function for the shadow
    bool position_clock_ = false;  // the vertex position follows a clock

    void error(std::string e) { shared_.out->errors.push_back(std::move(e)); failed_ = true; }
    void issue(std::string e) { if (std::find(shared_.out->issues.begin(), shared_.out->issues.end(), e) == shared_.out->issues.end()) shared_.out->issues.push_back(std::move(e)); }

    bool prepare() {
        for (const Node& n : graph_.nodes) {
            NodeInfo info;
            info.node = &n;
            info.kind = find_node_kind(n.kind);
            if (info.kind == nullptr) {
                shared_.unsupported.insert(n.kind);
            } else {
                info.ports = node_ports(*info.kind, n, graph_);
                for (const PortDef& p : info.ports) info.types[p.id] = p.type;
            }
            // a node's variables: its title in snake case and its id (sample_texture_2d_n4)
            std::string title = info.kind != nullptr ? snake_name(info.kind->title) : snake_name(n.kind);
            if (n.kind == "Property") title = "property";
            std::string id = safe_name(n.id);
            if (id.size() > 1 && id[0] == '_' && n.id[0] != '_') id.erase(0, 1);  // an id starting with a digit needs no extra underscore after the title
            info.var_prefix = title + "_" + id;
            nodes_.emplace(n.id, std::move(info));
        }
        // dependency order over every node (cycle check), inputs before the node, ids for stability
        std::map<std::string, int> state;
        std::function<bool(const std::string&)> visit = [&](const std::string& id) -> bool {
            int& s = state[id];
            if (s == 2) return true;
            if (s == 1) { error("the graph has a cycle through node " + id); return false; }
            s = 1;
            for (const Edge& e : edges_into(id)) if (!visit(e.from_node)) return false;
            s = 2;
            order_.push_back(id);
            return true;
        };
        std::vector<std::string> ids;
        for (const Node& n : graph_.nodes) ids.push_back(n.id);
        std::sort(ids.begin(), ids.end());
        for (const std::string& id : ids) if (!visit(id)) return false;
        for (const std::string& id : order_) concretize(nodes_.at(id));
        for (const Node& n : graph_.nodes) if (splits(n)) split_.insert(n.id);
        splits_ = !split_.empty();
        return true;
    }

    bool splits(const Node& n) const {
        if (n.kind != "ShadowPassSwitch") return false;
        const bool picture = graph_.input_edge(n.id, 0) != nullptr, shadow = graph_.input_edge(n.id, 1) != nullptr;
        if (picture || shadow) return picture != shadow || source(n.id, 0) != source(n.id, 1);
        const std::vector<PortDef>& ports = nodes_.at(n.id).ports;
        const auto value = [&](int port) { const auto it = n.inputs.find(port); return it != n.inputs.end() ? it->second.value : ports[static_cast<std::size_t>(port)].value; };
        return value(0) != value(1);
    }

    // the nodes the picture reads, or the shadow: past a switch each goes on through its own input alone
    void reach(const std::string& id, bool shadow, std::set<std::string>& seen) const {
        if (!seen.insert(id).second) return;
        for (const Edge& e : edges_into(id))
            if (!split_.contains(id) || e.to_port == (shadow ? 1 : 0)) reach(e.from_node, shadow, seen);
    }

    std::vector<Edge> edges_into(const std::string& node) const {
        std::vector<Edge> out;
        for (const Edge& e : graph_.edges) if (e.to_node == node) out.push_back(e);
        std::sort(out.begin(), out.end(), [](const Edge& a, const Edge& b) { return a.to_port < b.to_port; });
        return out;
    }

    // the output an input reads, through Redirect nodes; nullptr when unconnected
    std::pair<const NodeInfo*, int> source(const std::string& node, int port) const {
        const Edge* e = graph_.input_edge(node, port);
        int guard = 0;
        while (e != nullptr && guard++ < 256) {
            const auto it = nodes_.find(e->from_node);
            if (it == nodes_.end()) return {nullptr, 0};
            if (it->second.node->kind == "Redirect") { e = graph_.input_edge(e->from_node, 0); continue; }
            return {&it->second, e->from_port};
        }
        return {nullptr, 0};
    }

    ValueType output_type(const NodeInfo& n, int port) const {
        const auto it = n.types.find(port);
        return it != n.types.end() ? it->second : ValueType::Float;
    }

    void concretize(NodeInfo& n) {
        if (n.kind == nullptr) return;
        Ctx ctx(*this, n, StageMask::All, nullptr);
        if (n.kind->concretize != nullptr) { n.kind->concretize(ctx); return; }
        std::vector<ValueType> vectors, matrices;
        for (const PortDef& p : n.ports) {
            if (p.output) continue;
            const auto [src, sport] = source(n.node->id, p.id);
            if (src == nullptr) continue;
            const ValueType t = output_type(*src, sport);
            if (p.type == ValueType::DynamicVector) vectors.push_back(t);
            else if (p.type == ValueType::DynamicMatrix) matrices.push_back(t);
        }
        const ValueType dv = dynamic_vector_type(vectors), dm = dynamic_matrix_type(matrices);
        for (const PortDef& p : n.ports) {
            if (p.type == ValueType::DynamicVector || p.type == ValueType::DynamicValue) n.types[p.id] = dv;
            else if (p.type == ValueType::DynamicMatrix) n.types[p.id] = dm;
        }
    }

    std::string var(const NodeInfo& n, int port) const {
        if (n.kind != nullptr && n.kind->variable != nullptr) {
            std::string v = n.kind->variable(*n.node, port);
            if (v == "$node") return n.var_prefix;  // the node's own variable
            if (!v.empty()) return v;
        }
        // <title>_<id>_<port name in snake case>, the port id appended when two ports share that name
        std::string name = std::to_string(port);
        for (const PortDef& p : n.ports) if (p.id == port) { name = snake_name(p.shader_name); break; }
        int same = 0;
        for (const PortDef& p : n.ports) if (snake_name(p.shader_name) == name) ++same;
        return n.var_prefix + "_" + name + (same > 1 ? "_" + std::to_string(port) : std::string());
    }

    // an implicit property of an unconnected texture or sampler input
    std::string implicit(const std::string& node, int port, PropertyType type, const PortValue* value, const PortDef& def) {
        const std::string key = node + ":" + std::to_string(port);
        if (const auto it = implicit_.find(key); it != implicit_.end()) return it->second;
        PropertySlot s;
        s.reference = "_SGTexture_" + safe_name(instance_ + node) + "_" + std::to_string(port);
        const bool made = std::any_of(layout_->begin(), layout_->end(), [&](const PropertySlot& other) { return other.reference == s.reference; });  // by the function of the other pass or stage
        if (made) return implicit_[key] = s.reference;
        s.type = type;
        s.implicit = true;
        s.texture = value != nullptr ? value->texture : std::string();
        s.texture_default = def.texture_default;
        add_slot(s);
        implicit_[key] = s.reference;
        return s.reference;
    }
    std::string sampler_property(SamplerFilter f, SamplerWrap w) {
        const std::string name = sampler_name(f, w);
        for (const PropertySlot& s : *layout_) if (s.reference == name) return name;
        PropertySlot s;
        s.reference = name;
        s.type = PropertyType::SamplerState;
        s.implicit = true;
        s.filter = f;
        s.wrap = w;
        add_slot(s);
        return name;
    }
    void add_slot(PropertySlot& s) {
        s.offset = *slots_;
        switch (s.type) {
            case PropertyType::Texture2D: s.slots = 3; break;
            case PropertyType::Texture2DArray: case PropertyType::Texture3D: case PropertyType::Cubemap: s.slots = 2; break;
            case PropertyType::Matrix3: s.slots = 3; break;
            case PropertyType::Matrix4: s.slots = 4; break;
            case PropertyType::Gradient: case PropertyType::VirtualTexture: s.slots = 0; break;
            default: s.slots = 1; break;
        }
        if (s.global && s.slots > 0) {
            // a Global declaration: the values live in the renderer's global table, the block holds their index
            s.global_slots = std::max(s.slots, s.array_length);
            s.slots = 1;
            shared_.out->requirements |= kNeedsGlobals;
        }
        *slots_ += s.slots;
        layout_->push_back(s);
    }

    // the right-hand side of a property node: a sub-graph's parameter, a gradient's function, a texture object, the static
    std::string property_rhs(const Property& p) {
        if (!root_) {
            const auto it = subgraph_params_.find(p.id);
            if (it != subgraph_params_.end()) return it->second;
        }
        if (p.type == PropertyType::Gradient) return p.reference + "_gradient()";
        return texture_object(p.type, p.reference, p.use_tiling_offset);
    }

    ShadowInputs shadow_input(const NodeInfo& n, int port) const {
        if (const auto [src, output] = source(n.node->id, port); src != nullptr) {
            const auto it = src->shadow.find(output);
            return it != src->shadow.end() ? it->second : ShadowInputs{};
        }
        ShadowInputs result;
        for (const PortDef& p : n.ports) if (p.id == port && !p.output) {
            result.texture |= is_texture(p.type);
            if (const auto own = implicit_.find(n.node->id + ":" + std::to_string(port)); own != implicit_.end()) result.textures.insert(own->second);
            if (p.binding == Binding::None) continue;
            const auto value = n.node->inputs.find(port);
            result.bind(p.binding, value != n.node->inputs.end() ? value->second.space : p.space);
        }
        return result;
    }

    void shadow_moves(std::uint32_t requirement, std::string_view what, std::string_view why) {
        shared_.out->requirements |= requirement;
        if (shared_.out->shadow_frame.empty()) shared_.out->shadow_frame = std::string(what) + " follows " + (why.empty() ? std::string("a value of the frame") : std::string(why));
    }

    void shadow_cut(const ShadowInputs& reads, std::string_view what) {
        const ShadowInputs* const sources[] = {&reads, reads.normal ? &normal_ : nullptr, reads.tangent ? &tangent_ : nullptr};
        for (const ShadowInputs* from : sources) {
            if (from == nullptr) continue;
            if (from->frame) shadow_moves(kNeedsShadowAlphaUpdate, what, from->why);
            if (from->texture) shared_.out->requirements |= kNeedsShadowAlphaTexture;
        }
    }

    // Follow the same dependency order as the emitted stage, keeping each sub-graph output separate.
    void shadow_outputs(NodeInfo& n, const Ctx& ctx, bool casts) {
        const Node& node = *n.node;
        const std::string& kind = node.kind;
        if (kind == "SubGraph") return;
        ShadowInputs inputs;
        if (kind == "Keyword") {
            if (const Keyword* k = ctx.keyword()) {
                const int v = ctx.keyword_value(*k);
                if (k->kind == KeywordKind::Boolean) inputs = shadow_input(n, v != 0 ? 1 : 2);
                else if (!k->entries.empty()) inputs = shadow_input(n, k->entries[std::min(static_cast<std::size_t>(v), k->entries.size() - 1)].id);
            }
        } else if (kind == "Dropdown") {
            if (const Dropdown* d = graph_.find_dropdown(node.setting("dropdown")); d != nullptr && !d->entries.empty()) {
                const auto i = static_cast<std::size_t>(d->value);
                inputs = shadow_input(n, d->entries[i < d->entries.size() ? i : 0].id);
            }
        } else if (kind == "Property") {
            if (const Property* p = ctx.property()) {
                if (!root_) inputs.parameters.insert(p->reference);
                else inputs.frame = p->declaration == Declaration::Global;
                if (root_ && is_texture(property_value_type(p->type))) inputs.textures.insert(p->reference);
                inputs.clock = inputs.frame && !is_texture(property_value_type(p->type));
            }
        } else if (split_.contains(node.id)) {
            inputs = shadow_input(n, 1);
            inputs.clock = false;
            inputs.footprints.clear();
            inputs.draw(shadow_input(n, 0));
        } else {
            for (const PortDef& p : n.ports) if (!p.output) inputs.merge(shadow_input(n, p.id));
        }
        inputs.coordinates |= kind == "UV";
        inputs.frame |= (n.kind->requirements & (kNeedsTime | kNeedsSceneDepth | kNeedsSceneColor | kNeedsScreenPosition | kNeedsLighting | kNeedsTerrainSample | kNeedsInstanceId)) != 0;
        inputs.frame |= kind == "ViewDirection" || kind == "ViewVector" || kind == "Screen" || kind == "Fog" || kind == "Dither" ||
                        kind == "ParallaxMapping" || kind == "ParallaxOcclusionMapping";
        const std::string title = std::string(n.kind->title) + (kind == "CustomFunction" ? " " + node.setting("function", "CustomFunction") : " node " + node.id);
        bool cuts = false;
        if (kind == "CustomFunction") {
            std::string code = node.setting("body"), why;
            if (node.setting("source_type", "string") == "file" && (!shared_.options->resolve_include || !shared_.options->resolve_include(node.setting("file"), code, why))) code.clear();
            inputs.clock |= code_reads_time(code);
            for (const PropertySlot& s : *layout_) inputs.clock |= s.global && code_names(code, s.reference);
            const std::string name = node.setting("function", "CustomFunction") + "_float";
            const bool file = node.setting("source_type", "string") == "file";
            if (!file) {
                std::string head = "void " + name + "(";
                for (const PortDef& p : n.ports) head += "float " + p.shader_name + ", ";
                code = head + "float unused)\n{\n" + code + "\n}\n";
            }
            const CodeReads own = code_reads(code, name, *layout_);
            inputs.texture |= own.texture;
            cuts = own.cuts;
            if (!own.frame.empty() && !inputs.frame) {
                const std::size_t line = file ? own.line : own.line - std::min<std::size_t>(own.line, 2);
                inputs.why = own.line == 0 ? title + ", whose code is not found" :
                             title + (own.function == name ? ", which reads " : ", whose " + own.function + " reads ") + own.frame + " in line " + std::to_string(line) + (file ? " of " + node.setting("file") : " of its code");
            }
            inputs.frame |= !own.frame.empty();
        }
        if (kind == "Position" || kind == "NormalVector" || kind == "TangentVector" || kind == "BitangentVector") {
            Space space = Space::World;
            (void)space_from_name(node.setting("space"), space);
            inputs.bind(kind == "Position" ? Binding::Position : kind == "NormalVector" ? Binding::Normal :
                        kind == "TangentVector" ? Binding::Tangent : Binding::Bitangent, space);
        } else if (kind == "TransformationMatrix") {
            const auto matrix = node.setting("matrix", "model");
            inputs.frame |= matrix != "model" && matrix != "inverse_model";
        } else if (kind == "Transform" || (kind == "Triplanar" && node.setting("type") == "normal")) {
            const auto from = node.setting(kind == "Transform" ? "from" : "input_space", "object");
            const auto to = kind == "Transform" ? node.setting("to", "world") : node.setting("normal_output_space", "tangent");
            inputs.frame |= from != to && (from == "view" || from == "screen" || to == "view" || to == "screen");
            if (from != to && (from == "tangent" || to == "tangent")) inputs.normal = inputs.tangent = true;
        } else if (kind == "NormalFromHeight") {
            inputs.normal = true;
            inputs.tangent |= node.setting("space", "tangent") == "tangent";
        } else if (kind == "CustomInterpolator") {
            const int slot = custom_interpolator_slot(graph_, node.setting("block"));
            if (slot >= 0 && slot < 4) {
                inputs.frame = varying_[static_cast<std::size_t>(slot)].frame;
                inputs.why = varying_[static_cast<std::size_t>(slot)].why;
                inputs.texture = varying_[static_cast<std::size_t>(slot)].texture;
                inputs.coordinates = varying_[static_cast<std::size_t>(slot)].coordinates;
                inputs.textures = varying_[static_cast<std::size_t>(slot)].textures;
            }
        }
        if (!ctx.footprint.empty()) inputs.footprints.insert(ctx.footprint);
        for (const PortDef& p : n.ports) inputs.texture |= is_texture(p.type);
        if (inputs.frame && inputs.why.empty()) inputs.why = "the " + title;
        // a function that discards cuts the shadow whatever its outputs reach
        if (cuts && ctx.stage() == StageMask::Fragment) shared_.out->requirements |= kCutsFragments;
        if (cuts && casts && ctx.stage() == StageMask::Fragment) {
            shared_.fragment_discard = true;
            shadow_cut(inputs, "the discard");
            if (!inputs.parameters.empty()) shadow_moves(kNeedsShadowAlphaUpdate, "the discard", title + ", which takes an argument of its sub-graph");
        }
        for (const PortDef& p : n.ports) if (p.output) {
            n.shadow[p.id] = inputs;
            if (kind == "Camera" && p.id != 5) n.shadow[p.id].frame = true, n.shadow[p.id].why = "the " + title;  // Z buffer sign is constant
            if (kind == "VegetationInstance" && (p.id == 2 || p.id == 17)) n.shadow[p.id].frame = true, n.shadow[p.id].why = "the " + p.name + " of the " + title;  // the ground's textures stream, a front lays the plant down
            if (kind == "Time") n.shadow[p.id].clock = p.id < 3;     // the step between two frames is the frame's own
        }
    }

    // generates the nodes a stage's blocks depend on into `body`; returns the block assignments
    void generate_stage(const std::vector<std::string>& blocks, StageMask stage, std::vector<std::string>& body, std::vector<std::pair<std::string, std::string>>& assignments) {
        std::vector<std::string> order;
        std::set<std::string> seen;
        std::function<void(const std::string&)> collect = [&](const std::string& id) {
            if (!seen.insert(id).second) return;
            for (const Edge& e : edges_into(id)) collect(e.from_node);
            order.push_back(id);
        };
        for (const std::string& b : blocks) collect(b);
        // Select the lines of the picture, of the shadow and of its mask from the same emission.
        std::set<std::string> drawn, cast, cutout;
        const auto runs = [&](const std::set<std::string>& what, const std::string& id) { return split_.empty() || what.contains(id); };
        for (const std::string& b : blocks) {
            if (!split_.empty()) { reach(b, false, drawn); reach(b, true, cast); }
            const BlockDef* def = root_ && stage == StageMask::Fragment && casters_rest(shared_.options->domain) ? find_block(nodes_.at(b).node->setting("descriptor")) : nullptr;
            if (def && (def->bit == kBlockAlpha || def->bit == kBlockAlphaClipThreshold)) reach(b, true, cutout);
        }
        cast_body_.clear();
        for (const std::string& id : order) {
            NodeInfo& n = nodes_.at(id);
            std::vector<std::string> lines, shadow_lines;
            if (n.node->kind == "Block" || n.node->kind == "Redirect" || n.node->kind == "SubGraphOutput") continue;
            n.shadow.clear();
            Ctx ctx(*this, n, stage, &lines, shadow_);
            if (n.kind == nullptr) {
                continue;  // reported as unsupported; its readers take zero
            }
            if (n.node->kind == "TerrainSurface" && stage == StageMask::Vertex) {
                shared_.out->errors.push_back("TerrainSurface node is fragment-stage only");
                continue;
            }
            if (is_terrain_domain(shared_.options->domain) && n.node->kind == "Object") {
                shared_.out->errors.push_back("Object node is not supported in the terrain domain");
                continue;
            }
            if (shared_.options->domain != ShaderDomain::Vegetation && n.node->kind == "VegetationInstance") {
                shared_.out->errors.push_back("VegetationInstance node " + n.node->id + " reads a vegetation instance: only the vegetation domain draws one");
                continue;
            }
            if ((static_cast<std::uint32_t>(n.kind->stages) & static_cast<std::uint32_t>(stage)) == 0) {
                issue(std::string(n.kind->title) + " node " + n.node->id + " cannot run in the " + (stage == StageMask::Vertex ? "vertex" : "fragment") + " stage: its outputs read zero there");
                for (const PortDef& p : n.ports) if (p.output) lines.push_back(type_text(output_type(n, p.id)) + " " + var(n, p.id) + " = " + zero_of(output_type(n, p.id)) + ";");
            } else {
                shared_.out->requirements |= n.kind->requirements;
                if (n.kind->generate != nullptr) n.kind->generate(ctx);
                splits_ |= ctx.split;
                ctx.split |= split_.contains(id);
                if (casters_rest(shared_.options->domain)) shadow_outputs(n, ctx, runs(cast, id));
                if (root_ && ctx.split && n.kind->generate != nullptr) {
                    Ctx other(*this, n, stage, &shadow_lines, true);
                    n.kind->generate(other);
                }
            }
            if (runs(shadow_ ? cast : drawn, id)) body.insert(body.end(), lines.begin(), lines.end());
            if (!root_) continue;
            if (!ctx.split) shadow_lines = std::move(lines);
            if (cutout.contains(id)) for (const std::string& l : shadow_lines) cutout_body_ += "    " + l + "\n";
            if (runs(cast, id)) cast_body_.insert(cast_body_.end(), shadow_lines.begin(), shadow_lines.end());
        }
        for (const std::string& b : blocks) {
            NodeInfo& n = nodes_.at(b);
            if (n.node->kind == "SubGraphOutput") continue;
            const BlockDef* def = find_block(n.node->setting("descriptor"));
            Ctx ctx(*this, n, stage, &body);
            if (def == nullptr) {
                const std::string d = n.node->setting("descriptor");
                if (is_custom_block(*n.node)) {
                    // custom interpolators: up to four float4 varyings in stack order
                    const int slot = custom_interpolator_slot(graph_, d.substr(std::string_view("VertexDescription.").size()));
                    if (slot < 0 || slot > 3) { issue("custom interpolator " + d + ": JAGE's varyings carry four (custom0 to custom3), this one is dropped"); continue; }
                    varying_[slot] = shadow_input(n, 0);
                    assignments.emplace_back("custom" + std::to_string(slot), adapt(ctx.input(0), ctx.type(0), ValueType::Vector4));
                    continue;
                }
                issue("block " + d + " has no JAGE twin");
                continue;
            }
            if (casters_rest(shared_.options->domain)) {
                const ShadowInputs reads = shadow_input(n, 0);
                if (def->bit == kBlockPosition) {
                    if (stage == StageMask::Vertex) position_clock_ = reads.clock && shared_.options->domain == ShaderDomain::Mesh;
                    if (reads.frame) shadow_moves(kNeedsShadowPositionUpdate, "Position", reads.why);
                    if (reads.texture) shared_.out->requirements |= kNeedsShadowPositionTexture;
                }
                if (def->bit == kBlockNormal) normal_ = reads;
                if (def->bit == kBlockTangent) tangent_ = reads;
                if (def->bit == kBlockAlpha || def->bit == kBlockAlphaClipThreshold) {
                    sample_cutout_ |= reads.coordinates;
                    if (def->bit == kBlockAlpha && !reads.footprints.empty()) assignments.emplace_back("alpha_footprint", reads.footprint());
                    shadow_cut(reads, def->bit == kBlockAlpha ? "Alpha" : "Alpha Clip Threshold");
                    for (PropertySlot& s : *layout_) s.cutout |= reads.textures.contains(s.reference);
                }
            }
            shared_.out->blocks |= def->bit;
            if (def->bit == kBlockPosition && ctx.connected(0)) {
                shared_.out->blocks |= kBlockMoves;
                shared_.out->requirements |= kMovesVertices;
            }
            assignments.emplace_back(std::string(def->field), ctx.input(0));
        }
    }
};

const Graph& Ctx::graph() const { return g_.graph_; }

bool Ctx::connected(int port) const { return g_.graph_.input_edge(n_.node->id, port) != nullptr; }

ValueType Ctx::source_type(int port) const {
    const auto [src, sport] = g_.source(n_.node->id, port);
    return src != nullptr ? g_.output_type(*src, sport) : ValueType::Float;
}

std::string Ctx::var(int port) const { return g_.var(n_, port); }

std::string Ctx::input(int port) {
    const PortDef* def = this->port(port);
    const ValueType want = type(port);
    const Edge* e = g_.graph_.input_edge(n_.node->id, port);
    if (want == ValueType::SamplerState && e != nullptr) {
        auto& used = g_.shared_.out->sampler_texture_types;
        bool typed = false;
        for (const PortDef& p : n_.ports) {
            if (p.output) continue;
            switch (p.type) {
                case ValueType::Texture2D: used[0] = true; break;
                case ValueType::Texture2DArray: used[1] = true; break;
                case ValueType::Texture3D: used[2] = true; break;
                case ValueType::Cubemap: used[3] = true; break;
                default: continue;
            }
            typed = true;
        }
        if (!typed) used.fill(true);
    }
    if (def != nullptr && def->type == ValueType::PropertyConnectionState) {
        // a connection state input reads the property node's <var>_connected
        if (e == nullptr) return "false";
        const auto [src, sport] = g_.source(n_.node->id, port);
        return src == nullptr || src->kind == nullptr ? std::string("false") : g_.var(*src, sport) + "_connected";
    }
    if (e != nullptr) {
        const auto [src, sport] = g_.source(n_.node->id, port);
        if (src == nullptr || src->kind == nullptr) return zero_of(want);
        return adapt(g_.var(*src, sport), g_.output_type(*src, sport), want);
    }
    if (def == nullptr) return zero_of(want);
    const auto it = n_.node->inputs.find(port);
    const PortValue* value = it != n_.node->inputs.end() ? &it->second : nullptr;
    switch (want) {
        // an unconnected texture or sampler input reads an implicit property through the texture object builders
        case ValueType::Texture2D: return texture_object(PropertyType::Texture2D, g_.implicit(n_.node->id, port, PropertyType::Texture2D, value, *def), false);
        case ValueType::Texture2DArray: require(kNeedsTextureArrays); return texture_object(PropertyType::Texture2DArray, g_.implicit(n_.node->id, port, PropertyType::Texture2DArray, value, *def), false);
        case ValueType::Texture3D: require(kNeedsTexture3D); return texture_object(PropertyType::Texture3D, g_.implicit(n_.node->id, port, PropertyType::Texture3D, value, *def), false);
        case ValueType::Cubemap: require(kNeedsCubemaps); return texture_object(PropertyType::Cubemap, g_.implicit(n_.node->id, port, PropertyType::Cubemap, value, *def), false);
        case ValueType::SamplerState: return texture_object(PropertyType::SamplerState, g_.sampler_property(SamplerFilter::Linear, SamplerWrap::Repeat), false);
        case ValueType::Gradient: return gradient_text(nullptr);  // white, two opaque keys
        default: break;
    }
    if (def->binding == Binding::ScreenPosition) require(kNeedsScreenPosition);
    if (def->binding == Binding::UV) {
        const std::uint8_t ch = value != nullptr ? value->channel : def->channel;
        if (ch == 2 || ch == 3) require(kNeedsUv23);
    }
    const std::string text = default_value_text(*def, want, value);
    if (def->binding == Binding::ScreenPosition) return adapt(text, ValueType::Vector4, want);
    return def->binding == Binding::Position ? adapt(text, ValueType::Vector3, want) : text;
}

void Ctx::function(std::string_view name, std::string_view text) {
    Shared& s = g_.shared_;
    if (!s.function_names.insert(std::string(name)).second) return;
    s.functions.emplace_back(std::string(name), std::string(text));
}
void Ctx::require(std::uint32_t r) { g_.shared_.out->requirements |= r; }
std::string Ctx::texture_property(int port, PropertyType type, const std::string& texture, TextureDefault fallback) {
    PortValue v;
    v.texture = texture;
    PortDef d;
    d.texture_default = fallback;
    return g_.implicit(n_.node->id, port, type, &v, d);
}
std::string Ctx::sampler_state(SamplerFilter filter, SamplerWrap wrap) { return g_.sampler_property(filter, wrap); }
bool Ctx::read_include(const std::string& reference, std::string& text, std::string& error) {
    if (!g_.shared_.options->resolve_include) { error = "no include resolver for " + reference; return false; }
    return g_.shared_.options->resolve_include(reference, text, error);
}
void Ctx::issue(std::string message) { g_.issue(std::string(n_.kind != nullptr ? n_.kind->title : n_.node->kind) + " " + n_.node->id + ": " + message); }
const Property* Ctx::property() const { return g_.graph_.find_property(n_.node->setting("property")); }
const Keyword* Ctx::keyword() const { return g_.graph_.find_keyword(n_.node->setting("keyword")); }
int Ctx::keyword_value(const Keyword& k) const {
    const auto it = g_.shared_.keyword_values.find(k.reference);
    return it != g_.shared_.keyword_values.end() ? it->second : k.value;
}

bool Ctx::subgraph(std::string& function_name, std::vector<PortDef>& inputs, std::vector<PortDef>& outputs, std::string& err) {
    Shared& s = g_.shared_;
    const std::string ref = n_.node->setting("subgraph");
    if (!s.options->resolve_subgraph) { err = "no sub-graph resolver for " + ref; return false; }
    if (std::find(s.active_subgraphs.begin(), s.active_subgraphs.end(), ref) != s.active_subgraphs.end()) {
        err = "sub-graph cycle at " + ref;
        return false;
    }
    if (s.depth >= 16) { err = "sub-graphs nest deeper than 16 levels at " + ref; return false; }
    Graph sub;
    if (!s.options->resolve_subgraph(ref, sub, err)) return false;
    if (sub.kind != GraphKind::SubGraph) { err = ref + " is not a sub-graph"; return false; }
    // the dropdown values this node chooses (part of the function: each choice is its own function)
    std::string dropdowns;
    const core::json::Value* dv = n_.node->settings.find("dropdowns");
    for (Dropdown& d : sub.dropdowns) {
        if (dv != nullptr && dv->type() == core::json::Type::Object) if (const core::json::Value* v = dv->find(d.reference); v != nullptr && v->is_number()) d.value = core::saturate_cast<int>(v->as_double());
        dropdowns += "_" + std::to_string(d.value);
    }
    // keywords of the sub-graph join the shader's keywords
    for (const Keyword& k : sub.keywords) {
        if (!s.keyword_values.contains(k.reference)) {
            const auto it = s.options->keywords.find(k.reference);
            s.keyword_values[k.reference] = it != s.options->keywords.end() ? it->second : k.value;
            s.keyword_order.push_back(k.reference);
        }
    }
    const std::uint64_t h = core::fnv1a64(sub.write() + dropdowns);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(h));
    function_name = "sg_subgraph_" + snake_name(sub.name) + "_" + std::string(hex).substr(0, 8);
    if (stage_ == StageMask::Vertex) function_name += "_vertex";
    const std::string picture = function_name;
    split = s.split_functions.contains(picture);
    if (shadow_ && split) function_name += "_shadow";
    // the interface: properties in blackboard order as inputs, the output node's inputs as outputs
    const Node* output_node = nullptr;
    for (const Node& n : sub.nodes) if (n.kind == "SubGraphOutput") { output_node = &n; break; }
    if (output_node == nullptr) { err = ref + " has no SubGraphOutput node"; return false; }
    const core::json::Value* ids = n_.node->settings.find("property_ports");
    std::map<std::string, std::string> params;
    for (const Property& p : sub.properties) {
        PortDef in;
        in.id = static_cast<int>(ids != nullptr && ids->find(p.id) != nullptr ? ids->find(p.id)->as_int() : static_cast<std::int64_t>(inputs.size()));
        in.name = p.name;
        in.shader_name = p.reference;
        in.type = property_value_type(p.type);
        std::copy(p.value.begin(), p.value.end(), in.value.begin());
        inputs.push_back(in);
        params[p.id] = p.reference;
        if (p.custom_binding) {
            // whether the parent node's input is connected: "bool <reference>_<id>_connected" after the property
            PortDef state = in;
            state.type = ValueType::PropertyConnectionState;
            state.shader_name = p.reference + "_" + p.id + "_connected";
            inputs.push_back(state);
        }
    }
    const NodeKind* out_kind = find_node_kind("SubGraphOutput");
    if (out_kind == nullptr) { err = "SubGraphOutput kind missing"; return false; }
    for (const PortDef& p : node_ports(*out_kind, *output_node, sub)) { PortDef o = p; o.output = true; outputs.push_back(o); }
    const auto bind_outputs = [&] {
        if (!casters_rest(s.options->domain)) return;
        for (const auto& [port, reads] : s.shadow_outputs[picture]) {
            ShadowInputs& result = n_.shadow[port];
            result = reads;
            if (!reads.footprints.empty()) {
                for (PortDef& p : outputs) if (p.id == port) p.footprint = true;
                result.footprints = {var(port) + "_footprint"};
            }
            result.parameters.clear();
            result.drawn.clear();
            for (const PortDef& in : inputs) {
                if (reads.parameters.contains(in.shader_name)) result.merge(g_.shadow_input(n_, in.id));
                if (reads.drawn.contains(in.shader_name)) result.draw(g_.shadow_input(n_, in.id));
            }
        }
    };
    if (s.function_names.contains(function_name)) { bind_outputs(); return true; }
    // generate the sub-graph's body as its own function
    s.active_subgraphs.push_back(ref);
    ++s.depth;
    Generator child(sub, s, false, g_.instance_ + n_.node->id + "_");
    child.layout_ = g_.layout_;
    child.slots_ = g_.slots_;
    child.subgraph_params_ = params;
    child.shadow_ = shadow_;
    const bool ok = child.prepare();
    std::vector<std::string> body;
    std::vector<std::pair<std::string, std::string>> assigns;
    std::string text;
    if (ok) {
        child.generate_stage({output_node->id}, stage_, body, assigns);
        NodeInfo& out_info = child.nodes_.at(output_node->id);
        Ctx out_ctx(child, out_info, stage_, &body);
        if (casters_rest(s.options->domain)) {
            if (!shadow_) for (const PortDef& p : outputs) s.shadow_outputs[picture][p.id] = child.shadow_input(out_info, p.id);
            if (!shadow_ && child.splits_) { s.split_functions.insert(picture); split = true; }
            bind_outputs();
        }
        text = "void " + function_name + "(";
        bool first = true;
        for (const PortDef& p : inputs) { if (!first) text += ", "; first = false; text += type_text(p.type) + " " + p.shader_name; }
        if (!first) text += ", ";
        text += "SGInputs inputs";
        for (const PortDef& p : outputs) text += ", out " + type_text(out_info.types.count(p.id) ? out_info.types.at(p.id) : p.type) + " " + snake_name(p.shader_name) + "_" + std::to_string(p.id);
        for (const PortDef& p : outputs) if (p.footprint) text += ", out float footprint_" + std::to_string(p.id);
        text += ")\n{\n";
        for (const std::string& l : body) text += "    " + l + "\n";
        for (const PortDef& p : outputs) text += "    " + snake_name(p.shader_name) + "_" + std::to_string(p.id) + " = " + out_ctx.input(p.id) + ";\n";
        for (const PortDef& p : outputs) if (p.footprint) text += "    footprint_" + std::to_string(p.id) + " = " + (shadow_ ? std::string("0.0") : s.shadow_outputs[picture].at(p.id).footprint()) + ";\n";
        text += "}";
    }
    --s.depth;
    s.active_subgraphs.pop_back();
    if (!ok || child.failed_) { err = "sub-graph " + ref + " failed to generate"; return false; }
    function(function_name, text);
    return true;
}

std::string property_declarations(const std::vector<PropertySlot>& layout, const Graph& g, bool last_globals) {
    std::string decl, load, last;
    for (const PropertySlot& s : layout) {
        const std::string& r = s.reference;
        // the slot of the value: the per-instance block for values/tiling, the draw-uniform material block for handles/samplers/globals
        if (s.global) load += "    uint " + r + "_global = sg_material_slot_uint(" + std::to_string(s.offset) + ");\n";
        auto f4 = [&](int k) { return s.global ? "sg_global(" + r + "_global + " + std::to_string(k) + "u)" : "sg_slot(" + std::to_string(s.offset + static_cast<std::uint32_t>(k)) + ")"; };
        auto mf4 = [&](int k) { return s.global ? "sg_global(" + r + "_global + " + std::to_string(k) + "u)" : "sg_material_slot(" + std::to_string(s.offset + static_cast<std::uint32_t>(k)) + ")"; };
        auto mu = [&](int k, const char* c) { return "asuint(" + mf4(k) + "." + c + ")"; };
        // a static per value, loaded from its slots; a texture adds _sampler, _texel_size and (2D) _tiling_offset statics
        auto value = [&](const char* type, const std::string& rhs) {
            decl += std::string("static ") + type + " " + r + ";\n";
            load += "    " + r + " = " + rhs + ";\n";
            if (!last_globals || !s.global || s.type == PropertyType::SamplerState) return;
            std::string before = rhs;
            for (std::size_t at = before.find("sg_global"); at != std::string::npos; at = before.find("sg_global", at + 14)) before.insert(at + 3, "last_");
            last += "    uint " + r + "_global = sg_material_slot_uint(" + std::to_string(s.offset) + ");\n    " + r + " = " + before + ";\n";
        };
        auto handle = [&](bool st) {
            decl += "static uint " + r + ";\nstatic uint " + r + "_sampler;\nstatic float4 " + r + "_texel_size;\n";
            load += "    " + r + " = " + mu(0, "x") + ";\n    " + r + "_sampler = " + mu(0, "y") + ";\n    " + r + "_texel_size = " + mf4(1) + ";\n";
            if (st) {
                decl += "static uint " + r + "_flags;\nstatic float4 " + r + "_tiling_offset;\n";
                load += "    " + r + "_flags = " + mu(0, "z") + ";\n    " + r + "_tiling_offset = " + f4(2) + ";\n";
            }
        };
        switch (s.type) {
            case PropertyType::Float: case PropertyType::Boolean: value("float", f4(0) + ".x"); break;
            case PropertyType::Vector2: value("float2", f4(0) + ".xy"); break;
            case PropertyType::Vector3: value("float3", f4(0) + ".xyz"); break;
            case PropertyType::Vector4: case PropertyType::Color:
                // a global array reads its elements from the global table by index, as HLSL indexes a float4 array
                if (s.array_length > 0) value("SGGlobalArray", "sg_global_array(" + r + "_global, " + std::to_string(s.array_length) + "u)");
                else value("float4", f4(0));
                break;
            case PropertyType::Matrix2: value("float2x2", "float2x2(" + f4(0) + ".xy, " + f4(0) + ".zw)"); break;
            case PropertyType::Matrix3: value("float3x3", "float3x3(" + f4(0) + ".xyz, " + f4(1) + ".xyz, " + f4(2) + ".xyz)"); break;
            case PropertyType::Matrix4: value("float4x4", "float4x4(" + f4(0) + ", " + f4(1) + ", " + f4(2) + ", " + f4(3) + ")"); break;
            case PropertyType::SamplerState: value("uint", mu(0, "x")); break;
            case PropertyType::Texture2D: handle(true); break;
            case PropertyType::Texture2DArray: case PropertyType::Texture3D: case PropertyType::Cubemap: handle(false); break;
            case PropertyType::Gradient: {
                // a gradient is a constant of the graph: <reference>_gradient() returns it
                const Property* p = g.find_property(r);
                decl += "SGGradient " + r + "_gradient()\n{\n    return " + gradient_text(p != nullptr ? &p->gradient : nullptr) + ";\n}\n";
                break;
            }
            case PropertyType::VirtualTexture: break;  // reported unsupported; nothing to read
        }
    }
    std::string text = decl + "void load_graph_properties()\n{\n" + load + "}\n";
    if (last_globals) text += "void load_last_globals()\n{\n" + last + "}\n";
    return text;
}

}  // namespace

std::uint32_t block_bit(std::string_view descriptor) noexcept { const BlockDef* b = find_block(descriptor); return b != nullptr ? b->bit : 0u; }

namespace {
constexpr std::string_view kRecordWords = "\nwords";

template<typename Use>
void each_word(std::string_view code, const Use& use) {
    const auto part = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
    for (std::size_t i = 0; i < code.size();) {
        const std::size_t first = i;
        while (i < code.size() && part(code[i])) ++i;
        if (i > first && (code[first] < '0' || code[first] > '9')) use(code.substr(first, i - first));
        i += i == first ? 1 : 0;
    }
}
// Translate whole identifiers on output only, so file records keep the digest of the supplied text.
void append_function(std::string& source, std::string_view text) {
    std::size_t start = 0;
    if (text.contains("sg_hash_")) each_word(text, [&](std::string_view word) {
        const auto current = noise_hash_name(word);
        if (current == word) return;
        const auto at = static_cast<std::size_t>(word.data() - text.data());
        source.append(text.substr(start, at - start));
        source.append(current);
        start = at + word.size();
    });
    source.append(text.substr(start));
}

// The code by its digest, the same from its text and from its record.
std::string code_identity(std::string_view code) {
    return code.starts_with(kFunctionRecord) ? std::string(code.substr(0, code.find('\n'))) : std::string(kFunctionRecord) + core::sha256(code).hex();
}
}  // namespace

std::string word_digest(std::string_view word) {
    char hex[18];
    std::snprintf(hex, sizeof hex, " %016llx", static_cast<unsigned long long>(core::fnv1a64(word)));
    return hex;
}

bool code_names(std::string_view code, std::string_view name) {
    if (code.starts_with(kFunctionRecord)) {
        const std::size_t words = code.find(kRecordWords);
        return words != std::string_view::npos && code.find(word_digest(name), words) != std::string_view::npos;
    }
    bool named = false;
    each_word(code, [&](std::string_view word) { named = named || word == name; });
    return named;
}

std::string function_metadata(std::string_view text) {
    std::string result = code_identity(text);
    for (const auto& use : node_function_uses(text)) result += "\n" + use.name;
    for (const ResourceName& r : resource_names())
        if (text.find(r.name) != std::string_view::npos) { result += '\n'; result += r.name; }
    result += code_reads_record(text);
    std::set<std::string_view> words;  // a graph's global of the same name moves what the function gives
    each_word(text, [&](std::string_view word) { words.insert(word); });
    result += kRecordWords;
    for (const std::string_view word : words) result += word_digest(word);
    return result;
}

// A custom discard can cut a hole even when its output only feeds colour.
static std::string shadow_fragment(std::string& source, const Generator& gen, const std::vector<std::string>& cast, const std::vector<std::pair<std::string, std::string>>& assignments) {
    if (gen.shared_.fragment_discard && cast.empty())
        return "    SGSurface surface = graph_surface(sg_surface_inputs(input, front));\n    return sg_shadow(input, surface);\n}\n";
    if (gen.shared_.fragment_discard) {
        source += "SGSurface graph_shadow_surface(SGInputs inputs)\n{\n    SGSurface surface = sg_default_surface(inputs);\n";
        for (const std::string& l : cast) source += "    " + l + "\n";
        for (const auto& [field, value] : assignments) if (field != "alpha_footprint") source += "    surface." + field + " = " + value + ";\n";
        source += "    return surface;\n}\n";
        return "    SGSurface surface = graph_shadow_surface(sg_surface_inputs(input, front));\n    return sg_shadow(input, surface);\n}\n";
    }

    source += "SGSurface graph_shadow_mask(SGInputs inputs)\n{\n    SGSurface surface = sg_default_surface(inputs);\n" + gen.cutout_body_;
    for (const auto& [field, value] : assignments)
        if (field == "alpha" || field == "alpha_clip_threshold") source += "    surface." + field + " = " + value + ";\n";
    source += "    return surface;\n}\n";

    std::string body;
    if (gen.sample_cutout_) {
        body += "#if JAGE_SHADOW_PENUMBRA\n    if (gPush.ssao_sampler != 0u) {\n";
        body += "        float2 bounds = float2(1.0, -1.0);\n"
                "        bool half_mip = true;\n"
                "        [unroll] for (uint tap = 0u; tap < 4u; ++tap) {\n"
                "            SGSurface mask = graph_shadow_mask(sg_surface_inputs(sg_shadow_sample(input, tap), front));\n"
                "            float d = mask.alpha - mask.alpha_clip_threshold;\n"
                "            bounds = float2(min(bounds.x, d), max(bounds.y, d));\n"
                "            half_mip = half_mip && sun_half_mip(mask.alpha, mask.alpha_clip_threshold);\n"
                "        }\n"
                "        return sg_shadow(input, bounds, half_mip);\n    }\n#endif\n";
    }
    return body + "    SGSurface surface = graph_shadow_mask(sg_surface_inputs(input, front));\n    return sg_shadow(input, surface);\n}\n";
}

// Only a direct colour and the stack's constant or tangent-space defaults need no fragment bindings.
static std::string flat_colour(const Graph& graph, std::uint32_t blocks) {
    if (graph.target.material != TargetMaterial::Lit || graph.target.subsurface != SubsurfaceMode::None ||
        (blocks & (kBlockCoatMask | kBlockNormalOS | kBlockNormalWS)) != 0u) return {};
    for (const auto& id : graph.vertex_blocks) if (graph.input_edge(id, 0)) return {};
    std::string colour;
    for (const auto& id : graph.fragment_blocks) {
        const Edge* edge = graph.input_edge(id, 0);
        if (!edge) {
            const Node* block = graph.find_node(id);
            if (block->setting("descriptor") == "SurfaceDescription.NormalTS" && block->inputs.contains(0) && block->inputs.at(0).space != Space::Tangent) return {};
            continue;
        }
        const Node* source = graph.find_node(edge->from_node);
        if (graph.find_node(id)->setting("descriptor") != "SurfaceDescription.BaseColor" || !source || source->kind != "Property") return {};
        const Property* property = graph.find_property(source->setting("property"));
        if (!property || (property->type != PropertyType::Color && property->type != PropertyType::Vector4) || property->array_length != 0) return {};
        colour = property->reference;
    }
    return colour;
}

GeneratedShader generate(const Graph& graph, const GenerateOptions& options) {
    GeneratedShader out;
    Shared shared;
    shared.out = &out;
    shared.options = &options;
    for (const Keyword& k : graph.keywords) {
        const auto it = options.keywords.find(k.reference);
        shared.keyword_values[k.reference] = it != options.keywords.end() ? it->second : k.value;
        shared.keyword_order.push_back(k.reference);
    }
    if (graph.kind != GraphKind::Shader) { out.errors.push_back("a sub-graph generates inside the graphs that use it"); return out; }
    Generator gen(graph, shared, true, "");
    gen.layout_ = &out.properties;
    gen.slots_ = &out.block_slots;
    // the blackboard properties first, in blackboard order (the material inspector's order)
    for (const Property& p : graph.properties) {
        PropertySlot s;
        s.reference = p.reference;
        s.type = p.type;
        s.value = p.value;
        s.texture = p.texture;
        s.texture_default = p.texture_default;
        s.use_tiling_offset = p.use_tiling_offset;
        s.filter = p.filter;
        s.wrap = p.wrap;
        s.global = p.declaration == Declaration::Global;
        s.array_length = s.global ? p.array_length : 0;
        if (p.type == PropertyType::VirtualTexture) out.unsupported.push_back("VirtualTexture property " + p.reference);
        gen.add_slot(s);
    }
    // half precision (graph or node): JAGE generates single precision everywhere
    if (graph.precision == "half") out.issues.push_back("the graph asks for half precision: JAGE generates single precision (float)");
    for (const Node& n : graph.nodes) if (n.setting("precision") == "half") out.issues.push_back("node " + n.id + " (" + n.kind + ") asks for half precision: JAGE generates single precision (float)");
    if (!gen.prepare()) return out;
    std::vector<std::string> vbody, fbody;
    std::vector<std::pair<std::string, std::string>> vassign, fassign;
    gen.generate_stage(graph.vertex_blocks, StageMask::Vertex, vbody, vassign);
    std::vector<std::string> vcast = std::move(gen.cast_body_);  // empty where the shadow runs the picture's lines
    if (vcast == vbody) vcast.clear();
    gen.generate_stage(graph.fragment_blocks, StageMask::Fragment, fbody, fassign);
    std::vector<std::string> fcast = std::move(gen.cast_body_);
    if (fcast == fbody) fcast.clear();
    for (const std::string& u : shared.unsupported) out.unsupported.push_back(u);
    std::sort(out.unsupported.begin(), out.unsupported.end());
    out.unsupported.erase(std::unique(out.unsupported.begin(), out.unsupported.end()), out.unsupported.end());
    if (!out.errors.empty()) return out;
    for (const std::string& k : shared.keyword_order) out.keywords.emplace_back(k, shared.keyword_values[k]);

    const bool lit = graph.target.material == TargetMaterial::Lit;
    const bool leaf = lit && graph.target.subsurface == SubsurfaceMode::Leaf;
    const std::string leaf_args = leaf ? ", " + float_text(graph.target.translucency_distance) : std::string();
    const bool terrain_domain = is_terrain_domain(options.domain);
    const bool terrain_holes = options.domain == ShaderDomain::TerrainHoles;
    // the depth-normals prepass's mark: how the forward colour is fogged, so a reader of the lit frame can take the fog out (common.slang)
    const bool custom_fog = std::any_of(graph.nodes.begin(), graph.nodes.end(), [](const Node& n) { return n.kind == "Fog"; });
    const std::string_view mark_fog = custom_fog ? "kMarkOwnFog" : !lit && !graph.target.fog ? "kMarkUnfogged" : "kMarkFogged";
    const bool shading_plane = lit && graph.target.shadow_receiver_plane == ShadowReceiverPlane::ShadingNormal;
    const std::string mark_args = lit && !custom_fog && !shading_plane ? "" : std::string(lit ? ", true, " : ", false, ") + std::string(mark_fog) + (shading_plane ? ", true" : "");
    const bool vegetation = options.domain == ShaderDomain::Vegetation;
    if (vegetation) {
        // the engine places the plant: the graph's vertex blocks and custom interpolators are not read
        const bool placed = std::any_of(graph.vertex_blocks.begin(), graph.vertex_blocks.end(), [&](const std::string& b) { return graph.input_edge(b, 0) != nullptr; });
        if (placed) out.issues.push_back("the vegetation domain places each vertex itself: the graph's vertex stage is not used");
        out.requirements |= kNeedsTerrainSample;
    }
    std::string s;
    s += "// " + (options.label.empty() ? graph.name : options.label) + ": generated by JAGE's shader graph (manual 21) for the " + std::string(lit ? "lit" : "unlit") + " master stack; do not edit.\n";
    s += "// Custom function code converts float and bool implicitly as HLSL does (Boolean slots are float): the\n";
    s += "// renderer compiles generated graphs with Slang's warnings 30081 and 15205 off.\n";
    // the GL device's texture units by type (manual 07, "Texture slots"): the terrain family's split, or room for array and 3D views
    std::uint32_t array_props = 0u, volume_props = 0u;
    for (const PropertySlot& prop : out.properties) {
        if (prop.type == PropertyType::Texture2DArray) ++array_props;
        else if (prop.type == PropertyType::Texture3D) ++volume_props;
    }
    constexpr std::uint32_t kMin2DSlots = 6u;
    std::uint32_t array_slots = 0u;
    if (terrain_domain) {
        const std::uint32_t extra_arrays = (out.requirements & kNeedsTextureArrays) != 0 ? std::max(1u, array_props) : 0u;
        const std::uint32_t max_extra = 13u > 4u + kMin2DSlots ? 13u - 4u - kMin2DSlots : 0u;
        array_slots = 4u + std::min(extra_arrays, max_extra);
        if (extra_arrays > max_extra) {
            out.issues.push_back("the slots profile gives at most " + std::to_string(max_extra) + " graph texture array units beside 4 terrain arrays, 1 cube and " +
                                 std::to_string(kMin2DSlots) + " 2D units; the graph uses " + std::to_string(extra_arrays) + " texture arrays");
        }
    } else if (vegetation) {
        array_slots = 5u;
    } else if ((out.requirements & kNeedsTerrainSample) != 0) {
        array_slots = (out.requirements & kNeedsTextureArrays) != 0 ? 5u : 2u;
    } else if ((out.requirements & kNeedsTextureArrays) != 0) {
        array_slots = 3u;
    }
    const std::uint32_t wanted_volumes = (out.requirements & kNeedsTexture3D) != 0 ? std::max(1u, volume_props) : 0u;
    const std::uint32_t max_volumes = 13u > array_slots + kMin2DSlots ? 13u - array_slots - kMin2DSlots : 0u;
    const std::uint32_t volume_slots = std::min(wanted_volumes, max_volumes);
    if (wanted_volumes > max_volumes) {
        out.issues.push_back("the slots profile gives at most " + std::to_string(max_volumes) + " 3D texture units beside " +
                             std::to_string(array_slots) + " array, 1 cube and " + std::to_string(kMin2DSlots) +
                             " 2D units; the graph uses " + std::to_string(wanted_volumes) + " 3D textures");
    }
    out.texture_units = {13u - array_slots - volume_slots, array_slots, volume_slots, 1u};
    if (array_slots > 0 || volume_slots > 0) {
        s += "#define JAGE_SLOTS_2D " + std::to_string(out.texture_units[0]) + "\n";
        if (array_slots > 0) s += "#define JAGE_SLOTS_ARRAY " + std::to_string(array_slots) + "\n";
        s += "#define JAGE_SLOTS_CUBE 1\n";
        if (volume_slots > 0) s += "#define JAGE_SLOTS_3D " + std::to_string(volume_slots) + "\n";
    }
    // WGSL: the GL split's 2D units but those WebGPU's 16 a stage leave beside the other units and the pass textures (manual 07, "Pass textures")
    const std::uint32_t pass_textures = (lit || (out.requirements & kNeedsLighting) != 0) ? shaders::kWgslPassTextures : 1u;
    const std::uint32_t others = array_slots + volume_slots + ((out.requirements & kNeedsCubemaps) != 0 ? 1u : 0u) + pass_textures;
    const std::uint32_t wgsl_2d = shaders::kWgslStageTextures > others ? shaders::kWgslStageTextures - others : 0u;
    if (wgsl_2d < 13u - array_slots - volume_slots) s += "#define JAGE_SLOTS_2D_WGSL " + std::to_string(wgsl_2d) + "\n";
    s += "import shadergraph;\n";
    if (!terrain_domain && (out.requirements & kNeedsUv23) != 0) s += "// jage-uv23: compiled with JAGE_GRAPH_UV23=1\n";
    if (terrain_domain) s += "import terrain_cdlod_common;\n";
    if ((out.requirements & kNeedsTextureArrays) != 0) s += "import shadergraph_array;\n";
    if ((out.requirements & kNeedsTexture3D) != 0) s += "import shadergraph_volume;\n";
    if ((out.requirements & kNeedsGlobals) != 0) s += "import shadergraph_globals;\n";
    if ((out.requirements & kNeedsTerrainSample) != 0) s += "import shadergraph_terrain;\n";
    if (vegetation) s += "import shadergraph_vegetation;\n";
    s += "\n// ---- keywords of this variant ----\n";
    for (const auto& [k, v] : out.keywords) s += "static const int " + k + " = " + std::to_string(v) + ";\n";
    s += "\n// ---- material properties: " + std::to_string(out.block_slots) + " float4 slots of the property block ----\n";
    const bool last_globals = gen.position_clock_ && (out.requirements & kNeedsGlobals) != 0;
    s += property_declarations(out.properties, graph, last_globals);
    s += "\n// ---- node functions ----\n";
    std::string identity;
    std::size_t resume = 0;
    for (const auto& [name, text] : shared.functions) {
        if (name.starts_with("#include ")) {
            const auto body = std::string_view(text).substr(text.find('\n') + 1);
            identity.append(s, resume);
            identity += "\n" + name + "\n" + code_identity(body) + "\n";
        }
        s += '\n';
        append_function(s, text);
        s += '\n';
        if (name.starts_with("#include ")) resume = s.size();
    }
    char blocks[64];
    std::snprintf(blocks, sizeof blocks, "0x%xu", out.blocks);
    s += "\n// ---- the graph: the blocks of its master stack (BlockMask), the vertex and the fragment stage ----\n";
    s += "static const uint kSGBlocks = " + std::string(blocks) + ";\n\n";
    if (!terrain_domain && !vegetation) {
        s += "SGVertex graph_vertex(SGInputs inputs)\n{\n    SGVertex vertex = sg_default_vertex(inputs);\n";
        for (const std::string& l : vbody) s += "    " + l + "\n";
        for (const auto& [f, e] : vassign) s += "    vertex." + f + " = " + e + ";\n";
        s += "    return vertex;\n}\n\n";
        if (!vcast.empty()) {
            s += "SGVertex graph_shadow_vertex(SGInputs inputs)\n{\n    SGVertex vertex = sg_default_vertex(inputs);\n";
            for (const std::string& l : vcast) s += "    " + l + "\n";
            for (const auto& [f, e] : vassign) s += "    vertex." + f + " = " + e + ";\n";
            s += "    return vertex;\n}\n\n";
        }
    }
    s += "SGSurface graph_surface(SGInputs inputs)\n{\n    SGSurface surface = sg_default_surface(inputs);\n";
    for (const std::string& l : fbody) s += "    " + l + "\n";
    for (const auto& [f, e] : fassign) s += "    surface." + f + " = " + e + ";\n";
    s += "    return surface;\n}\n";
    const std::string shadow = terrain_domain ? std::string{} : shadow_fragment(s, gen, fcast, fassign);
    s += "\n// ---- entry points: the forward, depth-normals and shadow caster passes of the renderer ----\n";
    s += "#ifndef SV_JageInstance\n#if JAGE_VULKAN_BINDINGS || JAGE_BINDLESS_NATIVE_HANDLES || JAGE_BINDLESS_SLOTS\n#define SV_JageInstance SV_VulkanInstanceID\n#else\n#define SV_JageInstance SV_InstanceID\n#endif\n#endif\n";
    if (terrain_domain) {
        // the play entry's call and the Debug entry's: an unlit graph has no debug view, so both make the same call
        const std::string terrain_forward = lit
            ? "sg_terrain_forward_lit(i.position, i.world_position, i.clip_now, i.clip_prev, i.face, t.height_normal, t.specular_off, surface, kSGBlocks, m.flags, m.features, f.layers)"
            : "sg_terrain_forward_unlit(i.position, i.world_position, i.clip_now, i.clip_prev, surface" + std::string(graph.target.fog ? ", true" : "") + ")";
        const std::string terrain_forward_debug = lit
            ? "sg_terrain_forward_lit_debug(i.position, i.world_position, i.clip_now, i.clip_prev, i.face, t.height_normal, t.specular_off, surface, kSGBlocks, m.flags, m.features, f.layers)"
            : terrain_forward;
        // the prepass reads the layers and the graph only in a frame that wants its marks
        s += "TerrainDepthNormalsOut graph_depth_normals(TerrainVOut i)\n{\n"
             "    TerrainDepthNormalsOut o = terrain_depth_normals(gDrawBuffer, i);\n"
             "    if (prepass_marks()) {\n"
             "        TerrainFrame f = terrain_frame(gDrawBuffer);\n"
             "        Material m = terrain_material(gPush.material);\n"
             "        TerrainSurfaceOut t = terrain_eval_surface(f, m, i);\n"
             "        sg_begin_terrain_draw(gPush.material, m.graph_properties, m.flags, f.layers);\n"
             "        load_graph_properties();\n"
             "        SGSurface surface = graph_surface(sg_terrain_surface_inputs(i.position, i.world_position, i.local_grid.zw, t.albedo, t.normal, t.normal_ts, t.height_normal, t.specular, t.smoothness, t.metallic, t.planar_uv, t.far_blend, t.specular_off, t.occlusion));\n"
             "        o.normal.a = sg_terrain_prepass_mark(surface, m.flags, " + std::string(lit ? "true" : "false") + ", " + std::string(mark_fog) + ");\n"
             "    }\n"
             "    return o;\n}\n";
        s += "[shader(\"vertex\")]\nTerrainVOut vsTerrain(float3 position : POSITION, uint instance_id : SV_JageInstance)\n{\n    return terrain_vs(gDrawBuffer, gPush.draw_base, gPush.draw_stride, position, instance_id);\n}\n";
        if (terrain_holes) {
            for (const auto& [entry, call] : {std::pair<std::string_view, const std::string&>{"fsTerrainHoles", terrain_forward}, {"fsTerrainHolesDebug", terrain_forward_debug}}) {
                s += "[shader(\"fragment\")]\nSGForwardOut " + std::string(entry) + "(TerrainVOut i)\n{\n"
                     "    TerrainFrame f = terrain_frame(gDrawBuffer);\n"
                     "    bool cut = terrain_cut(f, i.slot_level.x, i.local_grid.xy);\n"
                     "    Material m = terrain_material(gPush.material);\n"
                     "    TerrainSurfaceOut t = terrain_eval_surface(f, m, i);\n"
                     "    sg_begin_terrain_draw(gPush.material, m.graph_properties, m.flags, f.layers);\n"
                     "    load_graph_properties();\n"
                     "    SGSurface surface = graph_surface(sg_terrain_surface_inputs(i.position, i.world_position, i.local_grid.zw, t.albedo, t.normal, t.normal_ts, t.height_normal, t.specular, t.smoothness, t.metallic, t.planar_uv, t.far_blend, t.specular_off, t.occlusion));\n"
                     "    SGForwardOut r = " + call + ";\n"
                     "    if (cut) discard;\n"
                     "    return r;\n}\n";
            }
            s += "[shader(\"fragment\")]\nTerrainDepthNormalsOut fsTerrainHolesDepthNormals(TerrainVOut i)\n{\n"
                 "    TerrainFrame f = terrain_frame(gDrawBuffer);\n"
                 "    bool cut = terrain_cut(f, i.slot_level.x, i.local_grid.xy);\n"
                 "    TerrainDepthNormalsOut o = graph_depth_normals(i);\n"
                 "    if (cut) discard;\n"
                 "    return o;\n}\n";
            s += "[shader(\"vertex\")]\nTerrainShadowVOut vsTerrainShadow(float3 position : POSITION, uint instance_id : SV_JageInstance)\n{\n    return terrain_shadow_vs(gDrawBuffer, gPush.draw_base, gPush.draw_stride, gPush.ssao, position, instance_id);\n}\n";
            s += "[shader(\"fragment\")]\nfloat4 fsTerrainHolesShadow(TerrainShadowVOut i) : SV_Target0\n{\n"
                 "    bool cut = terrain_cut(terrain_frame(gDrawBuffer), i.slot_level.x, i.local_grid.xy);\n"
                 "    float4 r = pack_shadow_depth(i.position.z);\n"
                 "    if (cut) discard;\n"
                 "    return r;\n}\n";
        } else {
            for (const auto& [entry, call] : {std::pair<std::string_view, const std::string&>{"fsTerrain", terrain_forward}, {"fsTerrainDebug", terrain_forward_debug}}) {
                s += "[shader(\"fragment\")]\nSGForwardOut " + std::string(entry) + "(TerrainVOut i)\n{\n"
                     "    TerrainFrame f = terrain_frame(gDrawBuffer);\n"
                     "    Material m = terrain_material(gPush.material);\n"
                     "    TerrainSurfaceOut t = terrain_eval_surface(f, m, i);\n"
                     "    sg_begin_terrain_draw(gPush.material, m.graph_properties, m.flags, f.layers);\n"
                     "    load_graph_properties();\n"
                     "    SGSurface surface = graph_surface(sg_terrain_surface_inputs(i.position, i.world_position, i.local_grid.zw, t.albedo, t.normal, t.normal_ts, t.height_normal, t.specular, t.smoothness, t.metallic, t.planar_uv, t.far_blend, t.specular_off, t.occlusion));\n"
                     "    return " + call + ";\n}\n";
            }
            s += "[shader(\"fragment\")]\nTerrainDepthNormalsOut fsTerrainDepthNormals(TerrainVOut i)\n{\n    return graph_depth_normals(i);\n}\n";
            s += "[shader(\"vertex\")]\nTerrainShadowVOut vsTerrainShadow(float3 position : POSITION, uint instance_id : SV_JageInstance)\n{\n    return terrain_shadow_vs(gDrawBuffer, gPush.draw_base, gPush.draw_stride, gPush.ssao, position, instance_id);\n}\n";
            s += "[shader(\"fragment\")]\nfloat4 fsTerrainShadow(TerrainShadowVOut i) : SV_Target0\n{\n    return pack_shadow_depth(i.position.z);\n}\n";
        }
    } else if (vegetation) {
        // the engine's vertex stage places the instance from its record; the fragment stages read the graph's surface
        const std::string forward_args = "(input, front, surface, kSGBlocks" + leaf_args + std::string((lit ? graph.target.shadow_receiver_plane == ShadowReceiverPlane::ShadingNormal : graph.target.fog) ? ", true" : "") + ")";
        s += "[shader(\"vertex\")]\nVegVaryings vsMain(SGAttributes input, uint instance_id : SV_JageInstance)\n{\n    return veg_vertex(input, instance_id, false);\n}\n";
        for (const auto& [entry, call] : {std::pair<std::string_view, std::string_view>{"fsMain", leaf ? "sg_forward_leaf" : lit ? "sg_forward_lit" : "sg_forward_unlit"}, {"fsMainDebug", leaf ? "sg_forward_leaf_debug" : lit ? "sg_forward_lit_debug" : "sg_forward_unlit"}})
            s += "[shader(\"fragment\")]\nSGForwardOut " + std::string(entry) + "(VegVaryings v, bool front : SV_IsFrontFace)\n{\n    SGVaryings input = veg_begin_fragment(v);\n    load_graph_properties();\n    SGSurface surface = graph_surface(sg_surface_inputs(input, front));\n    return " + std::string(call) + forward_args + ";\n}\n";
        s += "[shader(\"fragment\")]\nSGDepthNormalsOut fsDepthNormals(VegVaryings v, bool front : SV_IsFrontFace)\n{\n    SGVaryings input = veg_begin_fragment(v);\n    load_graph_properties();\n    SGSurface surface = graph_surface(sg_surface_inputs(input, front));\n    return sg_depth_normals(input, front, surface, kSGBlocks" + mark_args + ");\n}\n";
        s += "[shader(\"vertex\")]\nVegVaryings vsShadow(SGAttributes input, uint instance_id : SV_JageInstance)\n{\n    return veg_vertex(input, instance_id, true);\n}\n";
        s += "[shader(\"fragment\")]\nfloat4 fsShadow(VegVaryings v, bool front : SV_IsFrontFace) : SV_Target0\n{\n    sg_begin_shadow();\n    SGVaryings input = veg_begin_fragment(v);\n    load_graph_properties();\n" + shadow;
    } else {
        if (!shared.fragment_discard) out.requirements |= kSharedShadowDepth;
        const bool vertex_id = (out.requirements & kNeedsVertexId) != 0;
        const std::string vs_params = std::string("SGAttributes input, uint instance_id : SV_JageInstance") + (vertex_id ? ", uint vertex_id : SV_VertexID" : "");
        const std::string vid = vertex_id ? "vertex_id" : "0u";
        const std::string tint = flat_colour(graph, out.blocks);
        if (!tint.empty()) out.requirements |= kFlatColour;
        const std::string varyings = tint.empty() ? "SGVaryings" : "SGFlatVaryings";
        const std::string begin = tint.empty() ? "SGVaryings input, bool front : SV_IsFrontFace)\n{\n    sg_begin_draw(input.instance);\n    load_graph_properties();\n"
                                               : "SGFlatVaryings v, bool front : SV_IsFrontFace)\n{\n    SGVaryings input = sg_begin_flat(v);\n    " + tint + " = v.tint;\n";
        s += "[shader(\"vertex\")]\n" + varyings + " vsMain(" + vs_params + ")\n{\n    sg_begin_draw(sg_draw_record(instance_id));\n    load_graph_properties();\n    SGVertex vertex = graph_vertex(sg_vertex_inputs(input, " + vid + ", instance_id));\n";
        if (gen.position_clock_) {
            s += "    SGVaryings o = sg_build_varyings(input, vertex, kSGBlocks);\n    if (sg_begin_previous(" + std::string(last_globals ? "sg_globals_changed()" : "false") + "))\n    {\n";
            if (last_globals) s += "        load_last_globals();\n";
            s += "        o.clip_prev = sg_previous_clip(graph_vertex(sg_vertex_inputs(input, " + vid + ", instance_id)).position);\n    }\n    return o;\n}\n";
        } else if (!tint.empty()) s += "    return sg_flat_varyings(sg_build_varyings(input, vertex, kSGBlocks), " + tint + ");\n}\n";
        else s += "    return sg_build_varyings(input, vertex, kSGBlocks);\n}\n";
        const bool sub = lit && graph.target.subsurface != SubsurfaceMode::None && !leaf;
        const bool sub_skin = lit && graph.target.subsurface == SubsurfaceMode::Skin;
        if (sub_skin) out.requirements |= kNeedsSkin;
        const std::string_view play_call = !lit ? "sg_forward_unlit" : leaf ? "sg_forward_leaf" : !sub ? (tint.empty() ? "sg_forward_lit" : "sg_forward_lit_flat<0>") : sub_skin ? "sg_forward_lit_skin<true>" : "sg_forward_lit_skin<false>";
        const std::string_view debug_call = !lit ? "sg_forward_unlit" : leaf ? "sg_forward_leaf_debug" : !sub ? (tint.empty() ? "sg_forward_lit_debug" : "sg_forward_lit_flat<1>") : sub_skin ? "sg_forward_lit_skin_debug<true>" : "sg_forward_lit_skin_debug<false>";
        const std::string forward_args = "(input, front, surface, kSGBlocks" + leaf_args + std::string((lit ? graph.target.shadow_receiver_plane == ShadowReceiverPlane::ShadingNormal : graph.target.fog) ? ", true" : "") + ")";
        for (const auto& [entry, call] : {std::pair<std::string_view, std::string_view>{"fsMain", play_call}, {"fsMainDebug", debug_call}})
            s += "[shader(\"fragment\")]\nSGForwardOut " + std::string(entry) + "(" + begin + "    SGSurface surface = graph_surface(sg_surface_inputs(input, front));\n    return " + std::string(call) + forward_args + ";\n}\n";
        s += "[shader(\"fragment\")]\nSGDepthNormalsOut fsDepthNormals(" + begin + "    SGSurface surface = graph_surface(sg_surface_inputs(input, front));\n    return sg_depth_normals" + std::string(tint.empty() ? "" : "_flat") + "(input, front, surface, kSGBlocks" + mark_args + ");\n}\n";
        s += "[shader(\"vertex\")]\nSGVaryings vsShadow(" + vs_params + ")\n{\n    sg_begin_draw(sg_draw_record(instance_id));\n    load_graph_properties();\n    SGVertex vertex = " + std::string(vcast.empty() ? "graph_vertex" : "graph_shadow_vertex") + "(sg_vertex_inputs(input, " + vid + ", instance_id));\n    return sg_build_shadow_varyings(input, vertex, kSGBlocks);\n}\n";
        s += "[shader(\"fragment\")]\nfloat4 fsShadow(SGVaryings input, bool front : SV_IsFrontFace) : SV_Target0\n{\n    sg_begin_shadow();\n    sg_begin_draw(input.instance);\n    load_graph_properties();\n" + shadow;
        s += "#ifdef JAGE_IMPOSTOR_CAPTURE\n";
        s += "[shader(\"vertex\")]\nSGVaryings vsImpostorCapture(" + vs_params + ")\n{\n    sg_begin_draw(sg_draw_record(instance_id));\n    load_graph_properties();\n    SGVertex vertex = graph_vertex(sg_vertex_inputs(input, " + vid + ", instance_id));\n    vertex.position = input.position;\n    return sg_build_varyings(input, vertex, kSGBlocks);\n}\n";
        s += "[shader(\"fragment\")]\nSGImpostorCaptureOut fsImpostorCapture(SGVaryings input, bool front : SV_IsFrontFace)\n{\n    sg_begin_draw(input.instance);\n    load_graph_properties();\n    SGInputs inputs = sg_surface_inputs(input, front);\n    sg_capture_reset();\n    sg_capture_trans_value = 0.0;\n    sg_capture_sky_value = 0.0;\n    SGSurface s0 = graph_surface(inputs);\n    sg_capture_trans_value = 1.0;\n    SGSurface s1 = graph_surface(inputs);\n    sg_capture_trans_value = 0.0;\n    sg_capture_sky_value = 1.0;\n    SGSurface s2 = graph_surface(inputs);\n    return sg_impostor_capture_out(input, front, s0, max(s1.emission - s0.emission, float3(0.0, 0.0, 0.0)), max(s2.emission - s0.emission, float3(0.0, 0.0, 0.0)), kSGBlocks, " + std::string(lit ? "true" : "false") + leaf_args + ");\n}\n";
        s += "#endif\n";
    }
    out.source = std::move(s);
    out.hash = core::fnv1a64(resume ? identity.append(out.source, resume) : out.source);
    out.ok = true;
    return out;
}

}  // namespace jage::shadergraph
