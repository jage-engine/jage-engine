// The VFX graph compiler, passes 1 to 3 and 5 (manual 49, "Compiling"); strict code, so the derivation is the same on every machine.
#include "jage/vfx/graph_compile.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <tuple>

#include "jage/core/detmath.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/graph_library.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::vfx::graph {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using O = Opcode;

constexpr Rate F = Rate::Frame;
constexpr Rate P = Rate::Particle;
constexpr Rate C = Rate::Constant;

constexpr std::array<OpInfo, 125> kOps = {{
    {"const", 0, 0, C, false}, {"load_property", 0, 0, F, false}, {"load_frame", 0, 0, F, false}, {"asset_handle", 0, 0, F, false},
    {"load_attribute", 0, 0, P, false}, {"store_attribute", 1, 1, P, false}, {"load_source", 0, 0, P, false}, {"load_alive", 0, 0, P, false},
    {"kill", 1, 1, P, false}, {"cull", 1, 1, P, false},
    {"delta_time", 0, 0, F, false}, {"total_time", 0, 0, F, false}, {"particle_total_time", 0, 0, P, false}, {"system_seed", 0, 0, F, false},
    {"particle_id", 0, 0, P, false}, {"particle_seed", 0, 0, P, false}, {"spawn_index", 0, 0, P, false}, {"spawn_count", 0, 0, P, false},
    {"spawn_time", 0, 0, P, false}, {"strip_index", 0, 0, P, false}, {"index_in_strip", 0, 0, P, false},
    {"local_to_world", 0, 0, F, false}, {"world_to_local", 0, 0, F, false}, {"view_matrix", 0, 0, F, false}, {"camera", 0, 0, F, false},
    {"add", 2, 2, C, true}, {"sub", 2, 2, C, true}, {"mul", 2, 2, C, true}, {"div", 2, 2, C, true}, {"mod", 2, 2, C, false}, {"neg", 1, 1, C, true},
    {"rcp", 1, 1, C, true}, {"pow", 2, 2, C, true}, {"sqrt", 1, 1, C, true}, {"exp", 1, 1, C, true}, {"exp2", 1, 1, C, false}, {"log", 1, 1, C, false},
    {"log2", 1, 1, C, false}, {"log10", 1, 1, C, false}, {"min", 2, 2, C, true}, {"max", 2, 2, C, true}, {"clamp", 3, 3, C, true}, {"saturate", 1, 1, C, true},
    {"abs", 1, 1, C, true}, {"sign", 1, 1, C, true}, {"floor", 1, 1, C, true}, {"ceil", 1, 1, C, true}, {"round", 1, 1, C, true}, {"frac", 1, 1, C, true},
    {"lerp", 3, 3, C, true}, {"smoothstep", 3, 3, C, false}, {"sin", 1, 1, C, true}, {"cos", 1, 1, C, true}, {"tan", 1, 1, C, false}, {"asin", 1, 1, C, false},
    {"acos", 1, 1, C, false}, {"atan", 1, 1, C, false}, {"atan2", 2, 2, C, false},
    {"cmp_eq", 2, 2, C, true}, {"cmp_ne", 2, 2, C, true}, {"cmp_lt", 2, 2, C, true}, {"cmp_le", 2, 2, C, true}, {"cmp_gt", 2, 2, C, true}, {"cmp_ge", 2, 2, C, true},
    {"and", 2, 2, C, true}, {"or", 2, 2, C, true}, {"xor", 2, 2, C, true}, {"not", 1, 1, C, true}, {"select", 3, 3, C, true},
    {"bit_and", 2, 2, C, true}, {"bit_or", 2, 2, C, true}, {"bit_xor", 2, 2, C, true}, {"bit_not", 1, 1, C, true}, {"shl", 2, 2, C, true}, {"shr", 2, 2, C, true},
    {"convert", 1, 1, C, true}, {"slice", 1, 1, C, true}, {"insert", 2, 2, C, true}, {"construct", 1, 16, C, true}, {"swizzle", 1, 1, C, true},
    {"dot", 2, 2, C, true}, {"cross", 2, 2, C, true}, {"length", 1, 1, C, true}, {"normalize", 1, 1, C, true}, {"distance", 2, 2, C, true},
    {"rotate_2d", 3, 3, C, false}, {"rotate_3d", 4, 4, C, false}, {"look_at", 3, 3, C, false},
    {"transform_position", 2, 2, C, false}, {"transform_direction", 2, 2, C, false}, {"transform_vector", 2, 2, C, false},
    {"random", 1, 1, C, false}, {"random_direction", 2, 2, C, false}, {"noise", 5, 5, C, false}, {"curl_noise", 6, 6, C, false}, {"field_noise", 6, 6, C, false},
    {"sample_curve", 1, 1, C, false}, {"sample_gradient", 1, 1, C, false},
    {"sample_texture_2d", 3, 3, P, false, false}, {"sample_texture_3d", 3, 3, P, false, false}, {"sample_cubemap", 3, 3, P, false, false},
    {"sample_map", 2, 2, P, false, false}, {"sample_mesh", 2, 2, C, false}, {"sample_skinned_mesh", 2, 2, C, false}, {"sample_sdf", 3, 3, P, false, false},
    {"sample_point_cache", 2, 2, C, false}, {"sample_scene_depth", 1, 1, P, false, false}, {"sample_scene_color", 1, 1, P, false, false},
    {"sample_vector_field", 3, 3, P, false, false},
    {"sample_shape", 4, 4, C, false}, {"sequential", 2, 8, C, false}, {"position_mesh", 2, 2, C, false}, {"position_skinned_mesh", 2, 2, C, false},
    {"position_sdf", 6, 6, P, false, false}, {"position_point_cache", 2, 2, C, false}, {"position_depth", 3, 3, P, false, false},
    {"collide", 6, 6, P, false}, {"inside", 2, 2, P, false}, {"conform", 6, 6, P, false}, {"orient", 5, 5, P, false}, {"camera_fade", 3, 3, P, false},
    {"trigger_event", 2, 18, P, false}, {"write_record", 13, 13, P, false},
    {"gust_row", 0, 0, F, false}, {"scene_wind", 8, 8, C, false},
}};
static_assert(kOps.size() == static_cast<std::size_t>(O::SceneWind) + 1);

std::uint8_t lanes(PortType t) noexcept {
    switch (t) {
        case PortType::Curve: case PortType::Gradient: return 1;
        case PortType::Texture2D: case PortType::Texture3D: case PortType::Cubemap: case PortType::Mesh: case PortType::PointCache: return 1;
        case PortType::Dynamic: return 1;
        default: return static_cast<std::uint8_t>(component_count(t));
    }
}
RegType reg_type(PortType t) noexcept {
    switch (t) {
        case PortType::Int: return {Base::Int, 1};
        case PortType::Uint: return {Base::Uint, 1};
        case PortType::Bool: return {Base::Bool, 1};
        case PortType::Texture2D: case PortType::Texture3D: case PortType::Cubemap: case PortType::Mesh: case PortType::PointCache: return {Base::Uint, 1};
        default: return {Base::Float, lanes(t)};
    }
}
PortType vector_port(std::uint8_t w) noexcept { return w <= 1 ? PortType::Float : w == 2 ? PortType::Vector2 : w == 3 ? PortType::Vector3 : PortType::Vector4; }

// a value during lowering: its register in the current section, its type and where it lives
struct Val {
    std::uint32_t reg = kNoRegister;
    RegType type;
    PortType port = PortType::Float;
    Space space = Space::None;
};

enum class SectionKind : std::uint8_t { Frame, Initialize, Update, Output };

struct Sec {
    Section* s = nullptr;
    SectionKind kind = SectionKind::Frame;
    std::map<std::tuple<std::string, std::string, int>, Val> memo;
    std::map<std::string, Val> attrs;  // the current value of each attribute this section wrote or read
    std::set<std::string> written, loaded;
    Val collided;  // the OR of this update's collision hits
    std::map<std::string, std::uint32_t> cse;  // equal operations made once per section
};

bool shareable(Opcode c) noexcept {
    if (op_info(c).foldable) return true;
    switch (c) {
        case Opcode::DeltaTime: case Opcode::TotalTime: case Opcode::ParticleTotalTime: case Opcode::SystemSeed: case Opcode::ParticleId: case Opcode::ParticleSeed:
        case Opcode::SpawnIndex: case Opcode::SpawnCount: case Opcode::SpawnTime: case Opcode::StripIndex: case Opcode::IndexInStrip: case Opcode::LocalToWorld:
        case Opcode::WorldToLocal: case Opcode::ViewMatrix: case Opcode::Camera: case Opcode::LoadFrame: case Opcode::LoadProperty: case Opcode::AssetHandle:
        case Opcode::Random: case Opcode::RandomDirection: case Opcode::SampleCurve: case Opcode::SampleGradient: case Opcode::LoadSource:
        case Opcode::Mod: case Opcode::Exp2: case Opcode::Log: case Opcode::Log2: case Opcode::Log10: case Opcode::Tan: case Opcode::Asin: case Opcode::Acos:
        case Opcode::Atan: case Opcode::Atan2: case Opcode::Smoothstep:
            return true;
        default: return false;
    }
}

float lane_f(const Constant& c, std::size_t i) { return static_cast<float>(c.value[c.value.size() == 1 ? 0 : i]); }

}  // namespace

std::string_view base_name(Base b) noexcept {
    constexpr std::array<std::string_view, 4> n = {"float", "int", "uint", "bool"};
    return n[static_cast<std::size_t>(b)];
}
std::string_view rate_name(Rate r) noexcept {
    constexpr std::array<std::string_view, 3> n = {"constant", "frame", "particle"};
    return n[static_cast<std::size_t>(r)];
}
std::span<const OpInfo> opcode_table() noexcept { return kOps; }
const OpInfo& op_info(Opcode op) noexcept { return kOps[static_cast<std::size_t>(op)]; }

std::vector<float> sample_curve_table(std::span<const CurveKey> keys) {
    std::vector<float> out(kTableSamples);
    for (std::uint32_t k = 0; k < kTableSamples; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(kTableSamples - 1);
        out[k] = evaluate_keys(keys.data(), static_cast<std::uint32_t>(keys.size()), t);
    }
    return out;
}

std::vector<float> sample_gradient_table(const GradientKeys& g) {
    std::vector<float> out(kTableSamples * 4);
    auto blend = [&](auto const& keys, float t, auto value) {
        using K = std::decay_t<decltype(keys[0])>;
        if (keys.empty()) return value(K{});
        const std::size_t n = keys.size();
        if (n == 1 || t <= keys[0].time) return value(keys[0]);
        if (t >= keys[n - 1].time) return value(keys[n - 1]);
        std::size_t i = 0;
        while (i + 2 < n && keys[i + 1].time < t) ++i;
        const float span = keys[i + 1].time - keys[i].time;
        const float f = g.stepped ? 0.0f : (span > 0 ? (t - keys[i].time) / span : 1.0f);
        auto a = value(keys[i]);
        auto b = value(keys[i + 1]);
        for (std::size_t c = 0; c < a.size(); ++c) a[c] = a[c] + (b[c] - a[c]) * f;
        return a;
    };
    for (std::uint32_t k = 0; k < kTableSamples; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(kTableSamples - 1);
        const std::array<float, 3> rgb = g.colors.empty() ? std::array<float, 3>{1, 1, 1} : blend(g.colors, t, [](const ColorKey& c) { return std::array<float, 3>{c.color.r, c.color.g, c.color.b}; });
        const std::array<float, 1> a = g.alphas.empty() ? std::array<float, 1>{1} : blend(g.alphas, t, [](const ParticleAlphaKey& c) { return std::array<float, 1>{c.alpha}; });
        out[k * 4] = rgb[0];
        out[k * 4 + 1] = rgb[1];
        out[k * 4 + 2] = rgb[2];
        out[k * 4 + 3] = a[0];
    }
    return out;
}

float curve_table_bound(std::span<const CurveKey> keys) noexcept { return keys_bound(keys.data(), static_cast<std::uint32_t>(keys.size())); }
float gradient_table_bound(const GradientKeys& g) noexcept {
    float m = g.colors.empty() || g.alphas.empty() ? 1.0f : 0.0f;
    for (const ColorKey& k : g.colors) m = std::max({m, std::fabs(k.color.r), std::fabs(k.color.g), std::fabs(k.color.b)});
    for (const ParticleAlphaKey& k : g.alphas) m = std::max(m, std::fabs(k.alpha));
    return m;
}

core::ContentHash derivation_key(const Graph& g, const CompileOptions& options) {
    std::string text = g.write() + "\njage-vfxgraph-compiler " + std::to_string(kCompilerVersion) + "\n";
    std::map<std::string, const Graph*> used;
    std::vector<std::pair<const Graph*, int>> pending{{&g, 0}};
    while (!pending.empty()) {
        const auto [graph, depth] = pending.back();
        pending.pop_back();
        if (depth >= 64) continue;
        for (const Node& n : graph->nodes) {
            if (n.kind != "Subgraph" && n.kind != "SubgraphBlock") continue;
            const std::string ref = n.setting("graph");
            if (ref.empty() || used.count(ref) != 0) continue;
            const Graph* sub = options.subgraphs != nullptr && *options.subgraphs ? (*options.subgraphs)(ref) : nullptr;
            used[ref] = sub;
            if (sub != nullptr) pending.emplace_back(sub, depth + 1);
        }
    }
    for (const auto& [ref, sub] : used) text += "\nsub-graph " + ref + "\n" + (sub != nullptr ? sub->write() : std::string("unresolved\n"));
    return core::content_hash(text);
}

namespace {

// ---- pass 1: sub-graphs inlined ---------------------------------------------------------

Node inline_value(const std::string& id, PortType type, const PortValue& v) {
    Node n;
    n.id = id;
    n.kind = "Inline";
    n.settings = Value(Object{{"type", Value(port_type_name(type == PortType::Dynamic ? PortType::Float : type))}});
    n.inputs["value"] = v;
    return n;
}

bool flatten(const Graph& in, const SubgraphResolver* resolver, Graph& out, std::vector<Issue>& issues) {
    out = in;
    for (;;) {
        auto it = std::find_if(out.nodes.begin(), out.nodes.end(), [](const Node& n) { return n.kind == "Subgraph" || n.kind == "SubgraphBlock"; });
        if (it == out.nodes.end()) return true;
        const Node host = *it;
        const std::string ref = host.setting("graph");
        const Graph* sub = resolver != nullptr && *resolver && !ref.empty() ? (*resolver)(ref) : nullptr;
        const std::size_t depth = static_cast<std::size_t>(std::count(host.id.begin(), host.id.end(), '.'));
        if (sub == nullptr || depth >= 64) {
            issues.push_back(Issue{IssueKind::Error, host.id, sub == nullptr ? "sub-graph '" + ref + "' not resolved" : "sub-graph '" + ref + "' nests 64 levels deep: it includes itself", {}, -1, {}});
            std::erase_if(out.edges, [&](const Edge& e) { return e.from.node == host.id || e.to.node == host.id; });
            for (Context& c : out.contexts) std::erase(c.blocks, host.id);
            out.nodes.erase(it);
            continue;
        }
        if (out.nodes.size() + sub->nodes.size() > kMaxNodes) {
            issues.push_back(Issue{IssueKind::Error, host.id, "inlining sub-graph '" + ref + "' passes 65536 nodes", {}, -1, {}});
            return false;
        }
        const std::string prefix = host.id + ".";
        std::string why;
        // the host's inputs by exposed property, as an edge source or an Inline value
        std::map<std::string, PortRef> feeds;
        std::vector<Node> added;
        for (const Property& p : sub->properties) {
            if (!p.exposed) continue;
            if (const Edge* e = out.input_edge(host.id, p.id)) feeds[p.id] = e->from;
            else {
                const auto v = host.inputs.find(p.id);
                added.push_back(inline_value(prefix + "in." + p.id, property_port_type(p.type), v != host.inputs.end() ? v->second : p.value));
                feeds[p.id] = PortRef{added.back().id, "value"};
            }
        }
        for (const Property& p : sub->properties)
            if (!p.exposed) {
                added.push_back(inline_value(prefix + "in." + p.id, property_port_type(p.type), p.value));
                feeds[p.id] = PortRef{added.back().id, "value"};
            }
        for (const CustomAttribute& a : sub->attributes)
            if (out.find_attribute(a.name) == nullptr) out.attributes.push_back(a);
        std::map<std::string, std::string> property_nodes;  // sub Property node id -> property id
        const Node* output_node = nullptr;
        for (const Node& n : sub->nodes) {
            if (n.kind == "Property") { property_nodes[n.id] = n.setting("property"); continue; }
            if (n.kind == "SubgraphOutput") { output_node = &n; continue; }
            Node c = n;
            c.id = prefix + n.id;
            added.push_back(std::move(c));
        }
        auto source = [&](const PortRef& r) {
            const auto pn = property_nodes.find(r.node);
            if (pn != property_nodes.end() && feeds.count(pn->second) != 0) {
                PortRef f = feeds[pn->second];
                if (r.field >= 0) f.field = r.field;
                return f;
            }
            return PortRef{prefix + r.node, r.port, r.field};
        };
        std::vector<Edge> edges;
        for (const Edge& e : sub->edges) {
            if (output_node != nullptr && e.to.node == output_node->id) continue;
            if (property_nodes.count(e.to.node) != 0) continue;
            edges.push_back(Edge{source(e.from), PortRef{prefix + e.to.node, e.to.port, e.to.field}});
        }
        // the host's outputs: the sources of its SubgraphOutput inputs
        std::map<std::string, PortRef> results;
        if (output_node != nullptr) {
            NodePorts op;
            (void)node_ports(*sub, *output_node, op, why);
            for (std::size_t i = 0; i < op.inputs.size(); ++i) {
                const std::string& key = op.inputs[i].key;
                if (const Edge* e = sub->input_edge(output_node->id, key)) results[key] = source(e->from);
                else {
                    const auto v = output_node->inputs.find(key);
                    added.push_back(inline_value(prefix + "out." + std::to_string(i), op.inputs[i].type, v != output_node->inputs.end() ? v->second : op.inputs[i].value));
                    results[key] = PortRef{added.back().id, "value"};
                }
            }
        }
        for (Edge& e : out.edges)
            if (e.from.node == host.id) {
                const auto r = results.find(e.from.port);
                if (r != results.end()) e.from = PortRef{r->second.node, r->second.port, e.from.field >= 0 ? e.from.field : r->second.field};
            }
        std::erase_if(out.edges, [&](const Edge& e) { return e.from.node == host.id || e.to.node == host.id; });
        if (host.kind == "SubgraphBlock") {
            std::vector<std::string> blocks;
            const Context* owner = out.context_of(host.id);
            const Node* owner_node = owner != nullptr ? out.find_node(owner->node) : nullptr;
            const NodeKind* owner_kind = owner_node != nullptr ? find_kind(owner_node->kind) : nullptr;
            for (const Context& c : sub->contexts)
                for (const std::string& b : c.blocks) {
                    blocks.push_back(prefix + b);
                    const Node* bn = sub->find_node(b);
                    const NodeKind* bk = bn != nullptr ? find_kind(bn->kind) : nullptr;
                    if (bk != nullptr && owner_kind != nullptr && (bk->contexts & context_bit(owner_kind->context)) == 0)
                        issues.push_back(Issue{IssueKind::Error, host.id, "sub-graph '" + ref + "' holds " + bn->kind + ", which does not sit in " + owner_node->kind, {}, -1, {}});
                }
            for (Context& c : out.contexts) {
                const auto at = std::find(c.blocks.begin(), c.blocks.end(), host.id);
                if (at == c.blocks.end()) continue;
                const auto pos = c.blocks.erase(at);
                c.blocks.insert(pos, blocks.begin(), blocks.end());
            }
        }
        out.nodes.erase(std::find_if(out.nodes.begin(), out.nodes.end(), [&](const Node& n) { return n.id == host.id; }));
        for (Node& n : added) out.nodes.push_back(std::move(n));
        for (Edge& e : edges) out.edges.push_back(std::move(e));
    }
}

// ---- passes 2, 3 and 5: rates, lowering, liveness, layout ------------------------------

struct Compiler {
    const Graph& g;  // flattened
    const Graph& doc;
    Program& p;
    std::vector<Issue>& issues;
    std::map<std::string, Rate> rates;
    std::map<std::string, std::uint32_t> constant_index;
    std::map<std::string, std::uint32_t> table_index;
    std::map<std::uint32_t, std::uint32_t> frame_value_of;  // frame register -> frame value
    std::map<std::string, std::uint32_t> asset_index;
    std::map<std::string, PortType> asset_type;  // the port type each asset reference feeds first
    Sec frame;
    SystemProgram* sys = nullptr;
    std::uint32_t sys_index = 0;
    Space space = Space::Local;
    bool needs_age = false;
    bool needs_collision = false;
    std::map<std::string, std::uint32_t> system_of_init;

    Compiler(const Graph& flat, const Graph& document, Program& program, std::vector<Issue>& out) : g(flat), doc(document), p(program), issues(out) {
        frame.s = &p.frame;
        frame.kind = SectionKind::Frame;
    }

    void issue(IssueKind k, const std::string& node, std::string message) { issues.push_back(Issue{k, node, std::move(message), {}, -1, {}}); }

    // ---- emission and folding ----
    Val emit(Sec& s, Opcode code, RegType type, std::vector<std::uint32_t> args, std::uint32_t imm = 0, std::uint32_t imm2 = 0, const std::string& node = {}) {
        if (std::any_of(args.begin(), args.end(), [&](std::uint32_t a) { return a >= s.s->ops.size(); })) {
            issue(IssueKind::Error, node, std::string(op_info(code).name) + " lacks an argument: the compiler has no value for it");
            return constant(s, type.width == 0 ? RegType{Base::Float, 1} : type, {0.0});
        }
        if (op_info(code).foldable && std::all_of(args.begin(), args.end(), [&](std::uint32_t a) { return s.s->ops[a].code == O::Const; })) {
            std::vector<const Constant*> cs;
            for (const std::uint32_t a : args) cs.push_back(&p.constants[s.s->ops[a].imm]);
            Constant out;
            if (fold(code, type, cs, imm, imm2, out)) return constant(s, out.type, out.value);
        }
        std::string key;
        if (shareable(code)) {
            key = std::to_string(static_cast<int>(code)) + ":" + std::to_string(static_cast<int>(type.base)) + ":" + std::to_string(type.width) + ":" + std::to_string(imm) + ":" + std::to_string(imm2);
            for (const std::uint32_t a : args) key += "," + std::to_string(a);
            if (code == O::AssetHandle) key += ":" + node;
            if (const auto it = s.cse.find(key); it != s.cse.end() && it->second < s.s->ops.size()) {
                Val v;
                v.reg = it->second;
                v.type = type;
                v.port = reg_type_port(type);
                if (type.width == 16) v.port = PortType::Matrix4;
                return v;
            }
        }
        Op op;
        op.code = code;
        op.type = type;
        op.args = std::move(args);
        op.imm = imm;
        op.imm2 = imm2;
        op.node = node;
        s.s->ops.push_back(std::move(op));
        if (!key.empty()) s.cse[key] = static_cast<std::uint32_t>(s.s->ops.size() - 1);
        Val v;
        v.reg = static_cast<std::uint32_t>(s.s->ops.size() - 1);
        v.type = type;
        v.port = type.base == Base::Int ? PortType::Int : type.base == Base::Uint ? PortType::Uint : type.base == Base::Bool ? PortType::Bool : vector_port(type.width);
        if (type.width == 16) v.port = PortType::Matrix4;
        return v;
    }
    std::uint32_t constant_id(RegType type, std::vector<double> value) {
        for (double& d : value) d = canonical_number(d);
        value.resize(type.width, value.empty() ? 0.0 : value.back());
        std::string key = std::string(base_name(type.base)) + ":" + std::to_string(type.width);
        for (const double d : value) key += " " + core::json::shortest_number(d);
        auto it = constant_index.find(key);
        if (it == constant_index.end()) {
            it = constant_index.emplace(key, static_cast<std::uint32_t>(p.constants.size())).first;
            p.constants.push_back(Constant{type, value});
        }
        return it->second;
    }
    Val constant(Sec& s, RegType type, std::vector<double> value) {
        const std::uint32_t id = constant_id(type, std::move(value));
        for (std::uint32_t i = 0; i < s.s->ops.size(); ++i)
            if (s.s->ops[i].code == O::Const && s.s->ops[i].imm == id) return Val{i, type, type.base == Base::Float ? vector_port(type.width) : reg_type_port(type), Space::None};
        Op op;
        op.code = O::Const;
        op.type = type;
        op.imm = id;
        s.s->ops.push_back(std::move(op));
        return Val{static_cast<std::uint32_t>(s.s->ops.size() - 1), type, type.base == Base::Float ? vector_port(type.width) : reg_type_port(type), Space::None};
    }
    static PortType reg_type_port(RegType t) { return t.base == Base::Int ? PortType::Int : t.base == Base::Uint ? PortType::Uint : t.base == Base::Bool ? PortType::Bool : vector_port(t.width); }
    Val fconst(Sec& s, float v) { return constant(s, {Base::Float, 1}, {static_cast<double>(v)}); }

    static double lane_value(Base b, double v) {
        switch (b) {
            case Base::Float: return static_cast<double>(static_cast<float>(v));
            case Base::Int: return static_cast<double>(static_cast<std::int32_t>(std::clamp(v, -2147483648.0, 2147483647.0)));
            case Base::Uint: return static_cast<double>(static_cast<std::uint32_t>(std::clamp(v, 0.0, 4294967295.0)));
            case Base::Bool: return v != 0 ? 1.0 : 0.0;
        }
        return v;
    }

    bool fold(Opcode code, RegType type, const std::vector<const Constant*>& a, std::uint32_t imm, std::uint32_t imm2, Constant& out) {
        if (!fold_lanes(code, type, a, imm, imm2, out)) return false;
        return std::all_of(out.value.begin(), out.value.end(), [](double d) { return std::isfinite(d); });
    }
    bool fold_lanes(Opcode code, RegType type, const std::vector<const Constant*>& a, std::uint32_t imm, std::uint32_t imm2, Constant& out) {
        out.type = type;
        out.value.assign(type.width, 0.0);
        const std::size_t w = type.width;
        auto f = [&](std::size_t k, std::size_t i) { return lane_f(*a[k], i); };
        auto u = [&](std::size_t k, std::size_t i) { return static_cast<std::uint32_t>(a[k]->value[a[k]->value.size() == 1 ? 0 : i]); };
        auto set = [&](std::size_t i, double v) { out.value[i] = lane_value(type.base, v); };
        auto dbl = [](float x) { return static_cast<double>(x); };
        const bool fl = type.base == Base::Float;
        auto raw = [&](std::size_t k, std::size_t i) { return a[k]->value[std::min(i, a[k]->value.size() - 1)]; };
        auto bits = [&](std::size_t k, std::size_t i) { return static_cast<std::uint32_t>(static_cast<std::int64_t>(raw(k, i))); };
        auto wrapped = [&](std::size_t i, std::uint32_t r) { out.value[i] = type.base == Base::Int ? static_cast<double>(static_cast<std::int32_t>(r)) : type.base == Base::Bool ? (r != 0 ? 1.0 : 0.0) : static_cast<double>(r); };
        if (!fl && (code == O::Add || code == O::Sub || code == O::Mul || code == O::Neg)) {
            for (std::size_t i = 0; i < w; ++i) {
                const std::uint32_t x = bits(0, i), y = code == O::Neg ? 0u : bits(1, i);
                wrapped(i, code == O::Add ? x + y : code == O::Sub ? x - y : code == O::Mul ? x * y : 0u - x);
            }
            return true;
        }
        if (!fl && (code == O::Min || code == O::Max || code == O::Clamp || code == O::Abs || code == O::Sign)) {
            for (std::size_t i = 0; i < w; ++i) {
                const double x = raw(0, i);
                double r = x;
                if (code == O::Min) r = std::min(x, raw(1, i));
                if (code == O::Max) r = std::max(x, raw(1, i));
                if (code == O::Clamp) r = std::min(std::max(x, raw(1, i)), raw(2, i));
                if (code == O::Abs) r = std::fabs(x);
                if (code == O::Sign) r = x > 0 ? 1.0 : x < 0 ? -1.0 : 0.0;
                set(i, r);
            }
            return true;
        }
        if (!fl && (code == O::Lerp || code == O::Div || code == O::Sqrt || code == O::Rcp || code == O::Exp || code == O::Pow || code == O::Sin || code == O::Cos || code == O::Floor ||
                    code == O::Ceil || code == O::Round || code == O::Frac || code == O::Saturate)) return false;
        switch (code) {
            case O::Add: for (std::size_t i = 0; i < w; ++i) set(i, fl ? dbl(f(0, i) + f(1, i)) : a[0]->value[std::min(i, a[0]->value.size() - 1)] + a[1]->value[std::min(i, a[1]->value.size() - 1)]); return true;
            case O::Sub: for (std::size_t i = 0; i < w; ++i) set(i, fl ? dbl(f(0, i) - f(1, i)) : a[0]->value[std::min(i, a[0]->value.size() - 1)] - a[1]->value[std::min(i, a[1]->value.size() - 1)]); return true;
            case O::Mul: for (std::size_t i = 0; i < w; ++i) set(i, fl ? dbl(f(0, i) * f(1, i)) : a[0]->value[std::min(i, a[0]->value.size() - 1)] * a[1]->value[std::min(i, a[1]->value.size() - 1)]); return true;
            case O::Div:
                if (!fl) return false;
                for (std::size_t i = 0; i < w; ++i) set(i, dbl(f(0, i) / f(1, i)));
                return std::all_of(out.value.begin(), out.value.end(), [](double d) { return std::isfinite(d); });
            case O::Neg: for (std::size_t i = 0; i < w; ++i) set(i, fl ? dbl(-f(0, i)) : -a[0]->value[std::min(i, a[0]->value.size() - 1)]); return true;
            case O::Min: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::min(f(0, i), f(1, i)))); return true;
            case O::Max: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::max(f(0, i), f(1, i)))); return true;
            case O::Clamp: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::min(std::max(f(0, i), f(1, i)), f(2, i)))); return true;
            case O::Saturate: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::min(std::max(f(0, i), 0.0f), 1.0f))); return true;
            case O::Abs: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::fabs(f(0, i)))); return true;
            case O::Sign: for (std::size_t i = 0; i < w; ++i) set(i, f(0, i) > 0 ? 1.0 : f(0, i) < 0 ? -1.0 : 0.0); return true;
            case O::Floor: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::floor(f(0, i)))); return true;
            case O::Ceil: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::ceil(f(0, i)))); return true;
            case O::Round: for (std::size_t i = 0; i < w; ++i) set(i, dbl(std::nearbyint(f(0, i)))); return true;
            case O::Frac: for (std::size_t i = 0; i < w; ++i) set(i, dbl(f(0, i) - std::floor(f(0, i)))); return true;
            case O::Sqrt: for (std::size_t i = 0; i < w; ++i) { if (f(0, i) < 0) return false; set(i, dbl(std::sqrt(f(0, i)))); } return true;
            case O::Rcp: for (std::size_t i = 0; i < w; ++i) { if (f(0, i) == 0) return false; set(i, dbl(1.0f / f(0, i))); } return true;
            case O::Lerp: for (std::size_t i = 0; i < w; ++i) set(i, dbl(f(0, i) + (f(1, i) - f(0, i)) * f(2, i))); return true;
            case O::Sin: for (std::size_t i = 0; i < w; ++i) set(i, dbl(core::detmath::sinf(f(0, i)))); return true;
            case O::Cos: for (std::size_t i = 0; i < w; ++i) set(i, dbl(core::detmath::cosf(f(0, i)))); return true;
            case O::Exp: for (std::size_t i = 0; i < w; ++i) set(i, dbl(core::detmath::expf(f(0, i)))); return std::all_of(out.value.begin(), out.value.end(), [](double d) { return std::isfinite(d); });
            case O::Pow:
                for (std::size_t i = 0; i < w; ++i) { if (f(0, i) < 0) return false; set(i, dbl(core::detmath::powf(f(0, i), f(1, i)))); }
                return std::all_of(out.value.begin(), out.value.end(), [](double d) { return std::isfinite(d); });
            case O::CmpEq: case O::CmpNe: case O::CmpLt: case O::CmpLe: case O::CmpGt: case O::CmpGe: {
                const double x = a[0]->value[0], y = a[1]->value[0];
                const bool r = code == O::CmpEq ? x == y : code == O::CmpNe ? x != y : code == O::CmpLt ? x < y : code == O::CmpLe ? x <= y : code == O::CmpGt ? x > y : x >= y;
                set(0, r ? 1 : 0);
                return true;
            }
            case O::And: set(0, a[0]->value[0] != 0 && a[1]->value[0] != 0); return true;
            case O::Or: set(0, a[0]->value[0] != 0 || a[1]->value[0] != 0); return true;
            case O::Xor: set(0, (a[0]->value[0] != 0) != (a[1]->value[0] != 0)); return true;
            case O::Not: set(0, a[0]->value[0] == 0); return true;
            case O::Select: for (std::size_t i = 0; i < w; ++i) out.value[i] = (a[0]->value[0] != 0 ? a[1] : a[2])->value[std::min(i, (a[0]->value[0] != 0 ? a[1] : a[2])->value.size() - 1)]; return true;
            case O::BitAnd: set(0, u(0, 0) & u(1, 0)); return true;
            case O::BitOr: set(0, u(0, 0) | u(1, 0)); return true;
            case O::BitXor: set(0, u(0, 0) ^ u(1, 0)); return true;
            case O::BitNot: { const std::uint32_t inverted = ~u(0, 0); set(0, inverted); return true; }
            case O::Shl: set(0, u(1, 0) < 32 ? u(0, 0) << u(1, 0) : 0u); return true;
            case O::Shr: set(0, u(1, 0) < 32 ? u(0, 0) >> u(1, 0) : 0u); return true;
            case O::Convert: {
                const Constant& x = *a[0];
                for (std::size_t i = 0; i < w; ++i) {
                    double v = x.value.size() == 1 ? x.value[0] : i < x.value.size() ? x.value[i] : (imm == 1 && i == w - 1 ? 1.0 : 0.0);
                    if (type.base == Base::Int || type.base == Base::Uint) v = std::trunc(v);
                    set(i, v);
                }
                return true;
            }
            case O::Slice: for (std::size_t i = 0; i < w; ++i) out.value[i] = a[0]->value[std::min<std::size_t>(imm + i, a[0]->value.size() - 1)]; return true;
            case O::Insert: {
                out.value = a[0]->value;
                out.value.resize(w, 0.0);
                for (std::size_t i = 0; i < imm2 && imm + i < w; ++i) out.value[imm + i] = a[1]->value[std::min(i, a[1]->value.size() - 1)];
                return true;
            }
            case O::Construct: {
                out.value.clear();
                for (const Constant* c : a) out.value.insert(out.value.end(), c->value.begin(), c->value.end());
                out.value.resize(w, 0.0);
                return true;
            }
            case O::Swizzle: for (std::size_t i = 0; i < w; ++i) out.value[i] = a[0]->value[std::min<std::size_t>((imm >> (2 * i)) & 3u, a[0]->value.size() - 1)]; return true;
            case O::Dot: {
                float s = 0;
                for (std::size_t i = 0; i < a[0]->type.width; ++i) s = s + f(0, i) * f(1, i);
                set(0, dbl(s));
                return true;
            }
            case O::Cross: {
                set(0, dbl(f(0, 1) * f(1, 2) - f(0, 2) * f(1, 1)));
                set(1, dbl(f(0, 2) * f(1, 0) - f(0, 0) * f(1, 2)));
                set(2, dbl(f(0, 0) * f(1, 1) - f(0, 1) * f(1, 0)));
                return true;
            }
            case O::Length: case O::Normalize: case O::Distance: {
                float s = 0;
                for (std::size_t i = 0; i < a[0]->type.width; ++i) {
                    const float d = code == O::Distance ? f(0, i) - f(1, i) : f(0, i);
                    s = s + d * d;
                }
                const float l = std::sqrt(s);
                if (code != O::Normalize) { set(0, dbl(l)); return true; }
                if (l == 0) return false;
                for (std::size_t i = 0; i < w; ++i) set(i, dbl(f(0, i) / l));
                return true;
            }
            default: (void)imm2; return false;
        }
    }

    // ---- types and conversion ----
    Val convert(Sec& s, Val v, PortType to, Space to_space, const std::string& node) {
        if (v.reg == kNoRegister) return v;
        if (is_spaced(to)) {
            const Space from = v.space == Space::None ? space : v.space;
            const Space target = to_space == Space::None ? space : to_space;
            if (is_spaced(v.port) && from != target && s.kind != SectionKind::Frame) v = change_space(s, v, from, target, to, node);
        }
        const RegType want = to == PortType::Dynamic ? v.type : reg_type(to);
        if (!(want == v.type)) {
            const std::uint32_t pad_one = (to == PortType::Color || to == PortType::Vector4) && v.type.width == 3 ? 1u : 0u;
            v = emit(s, O::Convert, want, {v.reg}, pad_one, 0, node);
        }
        if (to != PortType::Dynamic) v.port = to;
        if (is_spaced(to)) v.space = to_space == Space::None ? space : to_space;
        return v;
    }
    Val matrix(Sec& s, Space from, Space to) {
        auto frame_matrix = [&](Opcode code) { return frame_val(s, emit(frame, code, {Base::Float, 16}, {})); };
        if (from == Space::Local && to == Space::World) return frame_matrix(O::LocalToWorld);
        if (from == Space::World && to == Space::Local) return frame_matrix(O::WorldToLocal);
        if (from == Space::World && to == Space::View) return frame_matrix(O::ViewMatrix);
        return Val{};
    }
    Val change_space(Sec& s, Val v, Space from, Space to, PortType kind, const std::string& node) {
        const Opcode code = kind == PortType::Position ? O::TransformPosition : kind == PortType::Direction ? O::TransformDirection : O::TransformVector;
        auto step = [&](Space a, Space b, Val x) {
            const Val m = matrix(s, a, b);
            if (m.reg == kNoRegister) return x;
            Val r = emit(s, code, {Base::Float, 3}, {m.reg, x.reg}, 0, 0, node);
            r.port = v.port;
            return r;
        };
        if (from == Space::View || (from == Space::Local && to == Space::Local) || from == to) return v;
        if (from == Space::Local && to == Space::View) return step(Space::World, Space::View, step(Space::Local, Space::World, v));
        return step(from, to, v);
    }

    // a frame register brought into a particle section
    Val frame_val(Sec& s, Val v) {
        if (&s == &frame || v.reg == kNoRegister) return v;
        const Op& op = p.frame.ops[v.reg];
        if (op.code == O::Const) {
            const Constant c = p.constants[op.imm];
            Val r = constant(s, c.type, c.value);
            r.port = v.port;
            r.space = v.space;
            return r;
        }
        auto it = frame_value_of.find(v.reg);
        if (it == frame_value_of.end()) {
            it = frame_value_of.emplace(v.reg, static_cast<std::uint32_t>(p.properties.frame_values.size())).first;
            p.properties.frame_values.push_back(FrameValue{v.reg, 0, 0, v.type.width});
        }
        Val r = emit(s, O::LoadFrame, v.type, {}, it->second);
        r.port = v.port;
        r.space = v.space;
        return r;
    }

    // ---- pass 2: rate classes, in one pass in topological order that also bounds the data depth ----
    static Rate intrinsic_rate(const Node& n) {
        const NodeKind* k = find_kind(n.kind);
        if (k != nullptr && !k->cpu_form) return Rate::Particle;
        static const std::set<std::string> particle = {"GetAttribute", "AgeOverLifetime", "ParticleTotalTime"};
        static const std::set<std::string> frame_kinds = {"DeltaTime", "TotalTime", "MainCamera", "LocalToWorld", "WorldToLocal", "SystemSeed", "Property", "ChangeSpace", "SceneWind",
                                                          "SampleMesh", "SampleSkinnedMesh", "SamplePointCache"};
        if (particle.count(n.kind) != 0) return Rate::Particle;
        if (frame_kinds.count(n.kind) != 0) return Rate::Frame;
        if (n.kind == "Random") {
            const std::string mode = n.setting("mode", "per_particle");
            return mode == "per_particle" || mode == "per_particle_strip" ? Rate::Particle : mode == "per_component" ? Rate::Frame : Rate::Constant;
        }
        return Rate::Constant;
    }
    bool rank() {
        std::map<std::string, std::vector<std::string>> out;
        std::map<std::string, int> indegree, depth;
        for (const Node& n : g.nodes) { indegree[n.id] = 0; depth[n.id] = 0; rates[n.id] = intrinsic_rate(n); }
        for (const Edge& e : g.edges) {
            if (indegree.count(e.from.node) == 0 || indegree.count(e.to.node) == 0) continue;
            out[e.from.node].push_back(e.to.node);
            ++indegree[e.to.node];
        }
        std::vector<std::string> ready;
        for (const auto& [id, d] : indegree) if (d == 0) ready.push_back(id);
        bool ok = true;
        while (!ready.empty()) {
            const std::string id = ready.back();
            ready.pop_back();
            if (depth[id] > static_cast<int>(kMaxDataDepth)) {
                issue(IssueKind::Error, id, "the data feeding this node is deeper than " + std::to_string(kMaxDataDepth) + " operators");
                ok = false;
                continue;
            }
            for (const std::string& next : out[id]) {
                depth[next] = std::max(depth[next], depth[id] + 1);
                rates[next] = std::max(rates[next], rates[id]);
                if (--indegree[next] == 0) ready.push_back(next);
            }
        }
        return ok;
    }
    Rate rate_of(const std::string& id) const {
        const auto it = rates.find(id);
        return it != rates.end() ? it->second : Rate::Constant;
    }

    // ---- lowering of data values ----
    Val default_of(Sec& s, PortType type, const PortValue& v) {
        if (type == PortType::Curve || type == PortType::Gradient) return Val{};
        if (is_asset(type)) {
            if (v.asset.empty()) return constant(s, {Base::Uint, 1}, {0});
            asset_type.emplace(v.asset, type);
            return frame_val(s, asset(v.asset));
        }
        const RegType t = reg_type(type == PortType::Dynamic ? vector_port(static_cast<std::uint8_t>(std::max<std::size_t>(1, std::min<std::size_t>(4, v.numbers.size())))) : type);
        std::vector<double> vals = v.numbers;
        if (vals.size() == 1 && t.width > 1 && !is_shape(type)) vals.resize(t.width, vals[0]);
        Val c = constant(s, t, vals);
        c.port = type == PortType::Dynamic ? vector_port(t.width) : type;
        c.space = is_spaced(type) ? v.space : Space::None;
        return c;
    }
    Val asset(const std::string& ref) {
        auto it = asset_index.find(ref);
        if (it == asset_index.end()) it = asset_index.emplace(ref, 0).first;
        return emit(frame, O::AssetHandle, {Base::Uint, 1}, {}, 0, 0, ref);
    }

    // the value an input reads: its edge (with fields), else its stored value, else the port default
    Val input(Sec& s, const Node& n, const NodePorts& ports, int port) {
        const PortSpec& spec = ports.inputs[static_cast<std::size_t>(port)];
        Val v;
        if (const Edge* e = g.input_edge(n.id, spec.key)) v = source(s, e->from);
        else {
            const auto it = n.inputs.find(spec.key);
            v = default_of(s, spec.type, it != n.inputs.end() ? it->second : spec.value);
        }
        if (v.reg == kNoRegister) return v;
        // fields set by their own edges
        const auto fields = port_fields(spec.type);
        std::uint32_t offset = 0;
        for (std::size_t f = 0; f < fields.size(); ++f) {
            const std::uint32_t width = lanes(fields[f].type);
            if (const Edge* e = g.input_edge(n.id, spec.key, static_cast<int>(f))) {
                if (v.type.width < component_count(spec.type)) v = convert(s, v, spec.type, Space::None, n.id);
                const Val part = convert(s, source(s, e->from), fields[f].type, Space::None, n.id);
                const Space keep = v.space;
                const PortType kp = v.port;
                v = emit(s, O::Insert, v.type, {v.reg, part.reg}, offset, width, n.id);
                v.space = keep;
                v.port = kp;
            }
            offset += width;
        }
        return convert(s, v, spec.type, is_spaced(spec.type) ? spec.value.space : Space::None, n.id);
    }

    Val source(Sec& s, const PortRef& from) {
        const Node* n = g.find_node(from.node);
        if (n == nullptr) return Val{};
        if (s.kind != SectionKind::Frame && rate_of(n->id) == Rate::Frame) {
            const Val fv = source(frame, from);
            return frame_val(s, fv);
        }
        const auto key = std::make_tuple(from.node, from.port, from.field);
        if (const auto it = s.memo.find(key); it != s.memo.end()) return it->second;
        NodePorts op;
        std::string why;
        int index = -1;
        if (node_ports(g, *n, op, why))
            for (std::size_t i = 0; i < op.outputs.size(); ++i) if (op.outputs[i].key == from.port) index = static_cast<int>(i);
        Val v = index < 0 ? Val{} : output(s, *n, index);
        if (index < 0) {
            if (find_kind(n->kind) != nullptr) issue(IssueKind::Error, n->id, n->kind + " has no output " + from.port);
            v = fconst(s, 0);
        }
        if (from.field >= 0 && v.reg != kNoRegister) {
            const auto fields = port_fields(v.port);
            std::uint32_t offset = 0;
            for (int f = 0; f < from.field && f < static_cast<int>(fields.size()); ++f) offset += lanes(fields[static_cast<std::size_t>(f)].type);
            const PortType ft = from.field < static_cast<int>(fields.size()) ? fields[static_cast<std::size_t>(from.field)].type : PortType::Float;
            const Space sp = v.space;
            v = emit(s, O::Slice, reg_type(ft), {v.reg}, offset, 0, n->id);
            v.port = ft;
            v.space = is_spaced(ft) ? sp : Space::None;
        }
        s.memo[key] = v;
        return v;
    }

    // dynamic operands: the smallest connected width other than 1, float unless every connected operand is an integer type
    RegType unify(const std::vector<Val>& vs, const Node& n, const NodePorts& ports) {
        std::uint8_t width = 0;
        Base base = Base::Float;
        bool any_int = false, all_int = true;
        int connected = 0;
        for (std::size_t i = 0; i < vs.size(); ++i) {
            if (i >= ports.inputs.size() || g.input_edge(n.id, ports.inputs[i].key) == nullptr) continue;
            ++connected;
            const RegType t = vs[i].type;
            if (t.width > 1 && t.width <= 4 && (width == 0 || t.width < width)) width = t.width;
            if (t.base == Base::Float) all_int = false;
            else { any_int = true; base = t.base; }
        }
        if (width == 0) {
            for (const Val& v : vs) if (v.type.width > 1 && v.type.width <= 4) width = std::max(width, v.type.width);
            if (width == 0) width = 1;
        }
        if (connected == 0 || !all_int || !any_int) base = Base::Float;
        return RegType{base, width};
    }

    Val op_node(Sec& s, const Node& n, Opcode code, std::size_t operands, PortType result_port = PortType::Dynamic) {
        NodePorts ports;
        std::string why;
        (void)node_ports(g, n, ports, why);
        std::vector<Val> vs;
        for (std::size_t i = 0; i < operands && i < ports.inputs.size(); ++i) vs.push_back(input(s, n, ports, static_cast<int>(i)));
        RegType t = unify(vs, n, ports);
        std::vector<std::uint32_t> args;
        for (Val& v : vs) {
            v = convert(s, v, t.base == Base::Float ? vector_port(t.width) : t.base == Base::Int ? PortType::Int : t.base == Base::Uint ? PortType::Uint : PortType::Bool, Space::None, n.id);
            if (v.type.width != t.width) v = emit(s, O::Convert, t, {v.reg}, 0, 0, n.id);
            args.push_back(v.reg);
        }
        const RegType out = result_port == PortType::Dynamic ? t : reg_type(result_port);
        Val r = emit(s, code, out, std::move(args), 0, 0, n.id);
        if (!vs.empty() && is_spaced(vs[0].port) && result_port == PortType::Dynamic) { r.port = vs[0].port; r.space = vs[0].space; }
        return r;
    }

    Val typed(Sec& s, const Node& n, Opcode code, PortType result, std::uint32_t imm = 0, std::uint32_t imm2 = 0) {
        NodePorts ports;
        std::string why;
        (void)node_ports(g, n, ports, why);
        std::vector<std::uint32_t> args;
        for (std::size_t i = 0; i < ports.inputs.size(); ++i) {
            const Val v = input(s, n, ports, static_cast<int>(i));
            if (v.reg != kNoRegister) args.push_back(v.reg);
        }
        Val r = emit(s, code, reg_type(result), std::move(args), imm, imm2, n.id);
        r.port = result;
        return r;
    }

    std::uint32_t table(const Node& n, int port, bool gradient) {
        Table t;
        t.gradient = gradient;
        t.node = n.id;
        PortValue value;
        NodePorts ports;
        std::string why;
        (void)node_ports(g, n, ports, why);
        std::string key;
        if (port < static_cast<int>(ports.inputs.size())) { value = ports.inputs[static_cast<std::size_t>(port)].value; key = ports.inputs[static_cast<std::size_t>(port)].key; }
        if (const auto it = n.inputs.find(key); it != n.inputs.end()) value = it->second;
        if (const Edge* e = g.input_edge(n.id, key)) {
            const Node* src = g.find_node(e->from.node);
            if (src != nullptr && src->kind == "Property") {
                const Property* prop = g.find_property(src->setting("property"));
                if (prop != nullptr) { t.property = prop->id; value = prop->value; }
            } else if (src != nullptr && src->kind == "Inline") {
                if (const auto it = src->inputs.find("value"); it != src->inputs.end()) value = it->second;
            }
        }
        t.samples = gradient ? sample_gradient_table(value.gradient) : sample_curve_table(value.curve);
        t.bound = gradient ? gradient_table_bound(value.gradient) : curve_table_bound(value.curve);
        std::string text = (gradient ? "g:" : "c:") + t.property + ":";
        for (const float f : t.samples) text += core::json::shortest_number(f) + " ";
        auto it = table_index.find(text);
        if (it == table_index.end()) {
            it = table_index.emplace(text, static_cast<std::uint32_t>(p.tables.size())).first;
            p.tables.push_back(std::move(t));
        }
        return it->second;
    }

    Val random01(Sec& s, const std::string& node, std::uint32_t k) {
        const std::uint32_t channel = hash32(static_cast<std::uint32_t>(core::fnv1a64(node)), k);
        Val seed = s.kind == SectionKind::Frame ? emit(s, O::SystemSeed, {Base::Uint, 1}, {}) : emit(s, O::ParticleSeed, {Base::Uint, 1}, {});
        return emit(s, O::Random, {Base::Float, 1}, {seed.reg}, channel, 0, node);
    }

    // an operator's output port
    Val output(Sec& s, const Node& n, int port) {
        const NodeKind* k = find_kind(n.kind);
        if (k == nullptr) return fconst(s, 0);
        const std::string& kind = n.kind;
        NodePorts ports;
        std::string why;
        if (!node_ports(g, n, ports, why)) { issue(IssueKind::Error, n.id, why); return fconst(s, 0); }
        if (k->node_class != NodeClass::Operator) { issue(IssueKind::Error, n.id, "a " + kind + " has no data outputs"); return fconst(s, 0); }
        if (s.kind == SectionKind::Frame && !k->cpu_form) {
            issue(IssueKind::Error, n.id, kind + " has no CPU form and cannot feed a per-frame input (a spawn, context or GPU event input)");
            return fconst(s, 0);
        }
        if (s.kind == SectionKind::Frame && rate_of(n.id) == Rate::Particle) {
            issue(IssueKind::Error, n.id, kind + " reads particle values where no particle exists (a spawn or frame input)");
            return fconst(s, 0);
        }
        static const std::map<std::string, Opcode> binary = {{"Add", O::Add}, {"Subtract", O::Sub}, {"Multiply", O::Mul}, {"Divide", O::Div}, {"Modulo", O::Mod},
            {"Power", O::Pow}, {"Minimum", O::Min}, {"Maximum", O::Max}, {"ArcTangent2", O::Atan2}};
        static const std::map<std::string, Opcode> unary = {{"Negate", O::Neg}, {"Reciprocal", O::Rcp}, {"SquareRoot", O::Sqrt}, {"Saturate", O::Saturate}, {"Absolute", O::Abs},
            {"Sign", O::Sign}, {"Floor", O::Floor}, {"Ceiling", O::Ceil}, {"Round", O::Round}, {"Fraction", O::Frac}, {"Sine", O::Sin}, {"Cosine", O::Cos}, {"Tangent", O::Tan},
            {"ArcSine", O::Asin}, {"ArcCosine", O::Acos}, {"ArcTangent", O::Atan}, {"Normalize", O::Normalize}};
        if (const auto it = binary.find(kind); it != binary.end()) return op_node(s, n, it->second, 2);
        if (const auto it = unary.find(kind); it != unary.end()) return op_node(s, n, it->second, 1);
        if (kind == "OneMinus") {
            const Val x = op_node(s, n, O::Neg, 1);
            return emit(s, O::Add, x.type, {x.reg, constant(s, x.type, {1.0}).reg}, 0, 0, n.id);
        }
        if (kind == "Exponent") return op_node(s, n, n.setting("base", "e") == "two" ? O::Exp2 : O::Exp, 1);
        if (kind == "Logarithm") { const std::string b = n.setting("base", "e"); return op_node(s, n, b == "two" ? O::Log2 : b == "ten" ? O::Log10 : O::Log, 1); }
        if (kind == "Clamp") return op_node(s, n, O::Clamp, 3);
        if (kind == "Lerp") return op_node(s, n, O::Lerp, 3);
        if (kind == "Smoothstep") return op_node(s, n, O::Smoothstep, 3);
        if (kind == "Remap") {
            NodePorts pr;
            (void)node_ports(g, n, pr, why);
            std::vector<Val> vs;
            for (int i = 0; i < 5; ++i) vs.push_back(input(s, n, pr, i));
            const RegType t = unify(vs, n, pr);
            for (Val& v : vs) v = convert(s, v, vector_port(t.width), Space::None, n.id);
            const Val num = emit(s, O::Sub, t, {vs[0].reg, vs[1].reg}, 0, 0, n.id);
            const Val den = emit(s, O::Sub, t, {vs[2].reg, vs[1].reg}, 0, 0, n.id);
            Val f = emit(s, O::Div, t, {num.reg, den.reg}, 0, 0, n.id);
            if (n.setting_flag("clamp")) f = emit(s, O::Saturate, t, {f.reg}, 0, 0, n.id);
            const Val span = emit(s, O::Sub, t, {vs[4].reg, vs[3].reg}, 0, 0, n.id);
            const Val scaled = emit(s, O::Mul, t, {f.reg, span.reg}, 0, 0, n.id);
            return emit(s, O::Add, t, {scaled.reg, vs[3].reg}, 0, 0, n.id);
        }
        if (kind == "Pi") return fconst(s, 3.14159265358979323846f);
        if (kind == "Compare") {
            const std::string c = n.setting("condition", "equal");
            const Opcode code = c == "not_equal" ? O::CmpNe : c == "less" ? O::CmpLt : c == "less_or_equal" ? O::CmpLe : c == "greater" ? O::CmpGt : c == "greater_or_equal" ? O::CmpGe : O::CmpEq;
            return typed(s, n, code, PortType::Bool);
        }
        if (kind == "Branch") {
            const Val pred = input(s, n, ports, 0);
            std::vector<Val> vs = {input(s, n, ports, 1), input(s, n, ports, 2)};
            const RegType t = unify({Val{}, vs[0], vs[1]}, n, ports);
            for (Val& v : vs) v = convert(s, v, vector_port(t.width), Space::None, n.id);
            return emit(s, O::Select, t, {pred.reg, vs[0].reg, vs[1].reg}, 0, 0, n.id);
        }
        if (kind == "And") return typed(s, n, O::And, PortType::Bool);
        if (kind == "Or") return typed(s, n, O::Or, PortType::Bool);
        if (kind == "Xor") return typed(s, n, O::Xor, PortType::Bool);
        if (kind == "Not") return typed(s, n, O::Not, PortType::Bool);
        if (kind == "BitwiseAnd") return typed(s, n, O::BitAnd, PortType::Uint);
        if (kind == "BitwiseOr") return typed(s, n, O::BitOr, PortType::Uint);
        if (kind == "BitwiseXor") return typed(s, n, O::BitXor, PortType::Uint);
        if (kind == "BitwiseComplement") return typed(s, n, O::BitNot, PortType::Uint);
        if (kind == "BitwiseLeftShift") return typed(s, n, O::Shl, PortType::Uint);
        if (kind == "BitwiseRightShift") return typed(s, n, O::Shr, PortType::Uint);
        if (kind == "Inline") {
            const PortType t = ports.outputs[0].type;
            if (t == PortType::Curve || t == PortType::Gradient) { issue(IssueKind::Error, n.id, "a curve or gradient value feeds only curve and gradient inputs"); return fconst(s, 0); }
            return input(s, n, ports, 0);
        }
        if (kind == "Dot") return op_node(s, n, O::Dot, 2, PortType::Float);
        if (kind == "Length") return op_node(s, n, O::Length, 1, PortType::Float);
        if (kind == "Distance") return op_node(s, n, O::Distance, 2, PortType::Float);
        if (kind == "Cross") return typed(s, n, O::Cross, PortType::Vector3);
        if (kind == "Swizzle") {
            const Val x = input(s, n, ports, 0);
            const std::string mask = n.setting("mask", "xyzw");
            std::uint32_t code = 0;
            for (std::size_t i = 0; i < mask.size(); ++i) {
                const char c = mask[i];
                const std::uint32_t idx = (c == 'x' || c == 'r') ? 0 : (c == 'y' || c == 'g') ? 1 : (c == 'z' || c == 'b') ? 2 : 3;
                code |= idx << (2 * i);
            }
            Val r = emit(s, O::Swizzle, {Base::Float, static_cast<std::uint8_t>(mask.size())}, {x.reg}, code, 0, n.id);
            r.port = ports.outputs[0].type;
            return r;
        }
        if (kind == "Append") {
            const Val a = input(s, n, ports, 0), b = input(s, n, ports, 1);
            const std::uint8_t w = static_cast<std::uint8_t>(std::min(4, a.type.width + b.type.width));
            return emit(s, O::Construct, {Base::Float, w}, {a.reg, b.reg}, 0, 0, n.id);
        }
        if (kind == "Split") {
            const Val x = input(s, n, ports, 0);
            Val r = emit(s, O::Slice, {Base::Float, 1}, {x.reg}, static_cast<std::uint32_t>(port), 0, n.id);
            return r;
        }
        if (kind == "Rotate2D") return typed(s, n, O::Rotate2D, PortType::Vector2);
        if (kind == "Rotate3D") return typed(s, n, O::Rotate3D, PortType::Vector3);
        if (kind == "LookAt") return typed(s, n, O::LookAt, PortType::Matrix4);
        if (kind == "ChangeSpace") {
            Space target = Space::World;
            (void)space_from_name(n.setting("space", "world"), target);
            Val x = input(s, n, ports, 0);
            const Space from = x.space == Space::None ? space : x.space;
            if (from != target) x = change_space(s, x, from, target, PortType::Vector, n.id);
            x.space = target;
            x.port = PortType::Vector;
            return x;
        }
        if (kind == "Random") {
            const std::string mode = n.setting("mode", "per_particle");
            const Val lo = input(s, n, ports, 0), hi = input(s, n, ports, 1);
            Val r;
            const std::uint32_t channel = hash32(static_cast<std::uint32_t>(core::fnv1a64(n.id)), 0);
            if (mode == "constant") {
                const Val seed = input(s, n, ports, 2);
                if (s.s->ops[seed.reg].code == O::Const) r = fconst(s, jage::vfx::random01(static_cast<std::uint32_t>(p.constants[s.s->ops[seed.reg].imm].value[0]), channel));
                else r = emit(s, O::Random, {Base::Float, 1}, {seed.reg}, channel, 0, n.id);
            } else if (mode == "per_particle_strip") {
                const Val strip = emit(s, O::StripIndex, {Base::Uint, 1}, {});
                r = emit(s, O::Random, {Base::Float, 1}, {strip.reg}, channel, 0, n.id);
            } else if (mode == "per_component") {
                const Val seed = frame_val(s, emit(frame, O::SystemSeed, {Base::Uint, 1}, {}));
                r = emit(s, O::Random, {Base::Float, 1}, {seed.reg}, channel, 0, n.id);
            } else {
                r = random01(s, n.id, 0);
            }
            return emit(s, O::Lerp, {Base::Float, 1}, {lo.reg, hi.reg, r.reg}, 0, 0, n.id);
        }
        if (kind == "Noise" || kind == "CurlNoise") {
            const std::string type = n.setting("type", "value");
            const std::string dims = n.setting("dimensions", "three");
            const std::uint32_t imm = (type == "gradient" ? 1u : type == "cellular" ? 2u : 0u) | ((dims == "one" ? 1u : dims == "two" ? 2u : 3u) << 4);
            std::vector<std::uint32_t> args;
            for (std::size_t i = 0; i < ports.inputs.size(); ++i) args.push_back(input(s, n, ports, static_cast<int>(i)).reg);
            if (kind == "CurlNoise") return emit(s, O::CurlNoise, {Base::Float, 3}, std::move(args), imm, 0, n.id);
            const Val range = Val{args.back(), {Base::Float, 2}};
            args.pop_back();
            const Val both = emit(s, O::Noise, {Base::Float, 4}, std::move(args), imm, 0, n.id);
            if (port == 1) return emit(s, O::Slice, {Base::Float, 3}, {both.reg}, 1, 0, n.id);
            const Val v = emit(s, O::Slice, {Base::Float, 1}, {both.reg}, 0, 0, n.id);
            const Val lo = emit(s, O::Slice, {Base::Float, 1}, {range.reg}, 0, 0, n.id), hi = emit(s, O::Slice, {Base::Float, 1}, {range.reg}, 1, 0, n.id);
            const Val half = emit(s, O::Mul, {Base::Float, 1}, {emit(s, O::Add, {Base::Float, 1}, {v.reg, fconst(s, 1).reg}).reg, fconst(s, 0.5f).reg});
            return emit(s, O::Lerp, {Base::Float, 1}, {lo.reg, hi.reg, half.reg}, 0, 0, n.id);
        }
        if (kind == "SampleCurve") {
            const std::uint32_t t = table(n, 0, false);
            return emit(s, O::SampleCurve, {Base::Float, 1}, {input(s, n, ports, 1).reg}, t, 0, n.id);
        }
        if (kind == "SampleGradient") {
            const std::uint32_t t = table(n, 0, true);
            Val r = emit(s, O::SampleGradient, {Base::Float, 4}, {input(s, n, ports, 1).reg}, t, 0, n.id);
            r.port = PortType::Color;
            return r;
        }
        static const std::map<std::string, Opcode> samplers = {{"SampleTexture2D", O::SampleTexture2D}, {"SampleTexture3D", O::SampleTexture3D}, {"SampleCubemap", O::SampleCubemap},
            {"SampleMesh", O::SampleMesh}, {"SampleSkinnedMesh", O::SampleSkinnedMesh}, {"SampleSdf", O::SampleSdf}, {"SamplePointCache", O::SamplePointCache},
            {"SampleSceneDepth", O::SampleSceneDepth}, {"SampleSceneColor", O::SampleSceneColor}};
        if (const auto it = samplers.find(kind); it != samplers.end()) {
            std::vector<std::uint32_t> args;
            std::uint8_t width = 0;
            for (const PortSpec& o : ports.outputs) width = static_cast<std::uint8_t>(width + lanes(o.type));
            for (std::size_t i = 0; i < ports.inputs.size(); ++i) args.push_back(input(s, n, ports, static_cast<int>(i)).reg);
            if (kind == "SampleSdf") { args.erase(args.begin() + 1); args.insert(args.begin() + 1, input(s, n, ports, 1).reg); }
            const std::string placement = n.setting("placement", "vertex");
            const Val all = emit(s, it->second, {Base::Float, width}, std::move(args), placement == "edge" ? 1u : placement == "surface" ? 2u : 0u, 0, n.id);
            std::uint32_t offset = 0;
            for (int i = 0; i < port; ++i) offset += lanes(ports.outputs[static_cast<std::size_t>(i)].type);
            const PortType ot = ports.outputs[static_cast<std::size_t>(port)].type;
            if (ports.outputs.size() == 1) { Val r = all; r.port = ot; return r; }
            // the sampler's lanes are floats: an integer output is sliced as a float and converted
            Val r = emit(s, O::Slice, {Base::Float, reg_type(ot).width}, {all.reg}, offset, 0, n.id);
            r.port = ot;
            if (reg_type(ot).base != Base::Float) r = emit(s, O::Convert, reg_type(ot), {r.reg}, 0, 0, n.id);
            r.port = ot;
            return r;
        }
        if (kind == "AgeOverLifetime") {
            const Val age = read_attr(s, "age"), life = read_attr(s, "lifetime");
            return emit(s, O::Div, {Base::Float, 1}, {age.reg, life.reg}, 0, 0, n.id);
        }
        if (kind == "DeltaTime") return emit(s, O::DeltaTime, {Base::Float, 1}, {}, 0, 0, n.id);
        if (kind == "TotalTime") return emit(s, O::TotalTime, {Base::Float, 1}, {}, 0, 0, n.id);
        if (kind == "ParticleTotalTime") return emit(s, O::ParticleTotalTime, {Base::Float, 1}, {}, 0, 0, n.id);
        if (kind == "SystemSeed") return emit(s, O::SystemSeed, {Base::Uint, 1}, {}, 0, 0, n.id);
        if (kind == "LocalToWorld") return emit(s, O::LocalToWorld, {Base::Float, 16}, {}, 0, 0, n.id);
        if (kind == "WorldToLocal") return emit(s, O::WorldToLocal, {Base::Float, 16}, {}, 0, 0, n.id);
        if (kind == "MainCamera") {
            const PortType ot = ports.outputs[static_cast<std::size_t>(port)].type;
            Val r = emit(s, O::Camera, reg_type(ot), {}, static_cast<std::uint32_t>(port), 0, n.id);
            r.port = ot;
            if (is_spaced(ot)) r.space = Space::World;
            return r;
        }
        if (kind == "SceneWind") {
            // the gust field's rows and the exposure at the effect come from the frame, the place is the node's
            std::vector<std::uint32_t> args{convert(s, input(s, n, ports, 0), PortType::Position, Space::World, n.id).reg};
            for (std::uint32_t row = 0; row < kGustRowCount; ++row) args.push_back(frame_val(s, emit(frame, O::GustRow, {Base::Uint, 4}, {}, row, 0, n.id)).reg);
            const Val all = emit(s, O::SceneWind, {Base::Float, 4}, std::move(args), 0, 0, n.id);
            Val r = emit(s, O::Slice, {Base::Float, static_cast<std::uint8_t>(port == 0 ? 3 : 1)}, {all.reg}, port == 0 ? 0u : 3u, 0, n.id);
            r.port = ports.outputs[static_cast<std::size_t>(port)].type;
            if (port == 0) r.space = Space::World;
            return r;
        }
        if (kind == "Property") {
            const std::string id = n.setting("property");
            const auto it = std::find_if(g.properties.begin(), g.properties.end(), [&](const Property& q) { return q.id == id; });
            if (it == g.properties.end()) { issue(IssueKind::Error, n.id, "unknown property " + id); return fconst(s, 0); }
            const PortType t = property_port_type(it->type);
            if (t == PortType::Curve || t == PortType::Gradient) { issue(IssueKind::Error, n.id, "a curve or gradient property feeds only curve and gradient inputs"); return fconst(s, 0); }
            Val r = emit(s, O::LoadProperty, reg_type(t), {}, static_cast<std::uint32_t>(it - g.properties.begin()), 0, n.id);
            r.port = t;
            return r;
        }
        if (kind == "GetAttribute") {
            const std::string attr = n.setting("attribute", "position");
            if (n.setting("location", "current") == "source") return read_source(s, attr, n.id);
            return read_attr(s, attr);
        }
        issue(IssueKind::Error, n.id, kind + " has no lowering");
        return fconst(s, 0);
    }

    // ---- attributes ----
    PortType attr_port(const std::string& name) {
        PortType t = PortType::Float;
        (void)attribute_type(g, name, t);
        return t;
    }
    Val attr_default(Sec& s, const std::string& name) {
        const PortType t = attr_port(name);
        std::vector<double> v;
        if (const AttributeInfo* a = find_standard_attribute(name)) v.assign(a->value.begin(), a->value.end());
        v.resize(component_count(t), 0.0);
        Val c = constant(s, reg_type(t), v);
        c.port = t;
        c.space = is_spaced(t) ? space : Space::None;
        return c;
    }
    Val read_attr(Sec& s, const std::string& name) {
        if (const auto it = s.attrs.find(name); it != s.attrs.end()) return it->second;
        static const std::map<std::string, std::pair<Opcode, Base>> derived = {{"particleId", {O::ParticleId, Base::Uint}}, {"seed", {O::ParticleSeed, Base::Uint}},
            {"spawnIndex", {O::SpawnIndex, Base::Uint}}, {"spawnCount", {O::SpawnCount, Base::Float}}, {"spawnTime", {O::SpawnTime, Base::Float}},
            {"stripIndex", {O::StripIndex, Base::Uint}}, {"particleIndexInStrip", {O::IndexInStrip, Base::Uint}}};
        Val v;
        if (name == "alive") {
            v = emit(s, O::LoadAlive, {Base::Bool, 1}, {});
            v.port = PortType::Bool;
            return v;
        }
        if (const auto it = derived.find(name); it != derived.end()) {
            v = emit(s, it->second.first, {it->second.second, 1}, {});
            v.port = attr_port(name);
            s.attrs[name] = v;
            return v;
        }
        if (s.kind == SectionKind::Frame) return attr_default(s, name);
        if (s.kind == SectionKind::Initialize) v = attr_default(s, name);
        else {
            const PortType t = attr_port(name);
            v = emit(s, O::LoadAttribute, reg_type(t), {}, attr_id(name));
            v.port = t;
            v.space = is_spaced(t) ? space : Space::None;
            s.loaded.insert(name);
        }
        s.attrs[name] = v;
        return v;
    }
    Val read_source(Sec& s, const std::string& name, const std::string& node) {
        if (s.kind != SectionKind::Initialize) { issue(IssueKind::Error, node, "source attributes exist only in an Initialize context"); return attr_default(s, name); }
        auto& list = sys->source_attributes;
        auto it = std::find(list.begin(), list.end(), name);
        if (it == list.end()) { list.push_back(name); it = list.end() - 1; }
        const PortType t = attr_port(name);
        Val v = emit(s, O::LoadSource, reg_type(t), {}, static_cast<std::uint32_t>(it - list.begin()), 0, node);
        v.port = t;
        v.space = is_spaced(t) ? space : Space::None;
        return v;
    }
    std::map<std::string, std::uint32_t> attr_ids;
    std::vector<std::string> attr_names;
    std::uint32_t attr_id(const std::string& name) {
        auto it = attr_ids.find(name);
        if (it == attr_ids.end()) {
            it = attr_ids.emplace(name, static_cast<std::uint32_t>(attr_names.size())).first;
            attr_names.push_back(name);
        }
        return it->second;
    }
    void write_attr(Sec& s, const std::string& name, Val v, const std::string& composition, Val blend, const std::string& node) {
        if (v.reg == kNoRegister) return;
        if (name == "alive") {
            const Val dead = emit(s, O::Not, {Base::Bool, 1}, {convert(s, v, PortType::Bool, Space::None, node).reg}, 0, 0, node);
            emit(s, O::Kill, {Base::Float, 0}, {dead.reg}, 0, 0, node);
            return;
        }
        const AttributeInfo* info = find_standard_attribute(name);
        if (info != nullptr && info->read_only && name.rfind("collision", 0) != 0) { issue(IssueKind::Error, node, "attribute " + name + " is read only"); return; }
        const PortType t = attr_port(name);
        v = convert(s, v, t, Space::None, node);
        if (composition != "overwrite" && !composition.empty()) {
            const Val cur = read_attr(s, name);
            const Opcode code = composition == "add" ? O::Add : composition == "multiply" ? O::Mul : O::Lerp;
            if (code == O::Lerp) {
                const Val b = convert(s, blend, vector_port(cur.type.width), Space::None, node);
                v = emit(s, O::Lerp, cur.type, {cur.reg, v.reg, b.reg}, 0, 0, node);
            } else {
                v = emit(s, code, cur.type, {cur.reg, v.reg}, 0, 0, node);
            }
            v.port = t;
            v.space = cur.space;
        }
        s.attrs[name] = v;
        s.written.insert(name);
    }

    // ---- blocks ----
    std::vector<Val> block_inputs(Sec& s, const Node& n, const NodePorts& ports) {
        std::vector<Val> out;
        for (std::size_t i = 0; i < ports.inputs.size(); ++i) {
            const PortType t = ports.inputs[i].type;
            if (t == PortType::Curve || t == PortType::Gradient) { out.push_back(Val{}); continue; }
            out.push_back(input(s, n, ports, static_cast<int>(i)));
        }
        return out;
    }
    Val vadd(Sec& s, Val a, Val b, const std::string& node) { Val r = emit(s, O::Add, a.type, {a.reg, b.reg}, 0, 0, node); r.port = a.port; r.space = a.space; return r; }
    Val vmul(Sec& s, Val a, Val b, const std::string& node) {
        if (b.type.width != a.type.width) b = emit(s, O::Convert, a.type, {b.reg}, 0, 0, node);
        Val r = emit(s, O::Mul, a.type, {a.reg, b.reg}, 0, 0, node);
        r.port = a.port;
        r.space = a.space;
        return r;
    }
    Val dt(Sec& s) { return frame_val(s, emit(frame, O::DeltaTime, {Base::Float, 1}, {})); }
    Val speed(Sec& s, const Node& n, const std::vector<Val>& in, std::size_t lo, std::size_t hi) {
        if (n.setting("speed_mode", "constant") != "random") return in[lo];
        return emit(s, O::Lerp, {Base::Float, 1}, {in[lo].reg, in[hi].reg, random01(s, n.id, 7).reg}, 0, 0, n.id);
    }
    Val randoms3(Sec& s, const std::string& node) {
        const Val a = random01(s, node, 1), b = random01(s, node, 2), c = random01(s, node, 3);
        return emit(s, O::Construct, {Base::Float, 3}, {a.reg, b.reg, c.reg}, 0, 0, node);
    }

    void block(Sec& s, const Node& n, ContextKind ctx) {
        const NodeKind* k = find_kind(n.kind);
        if (k == nullptr) return;
        NodePorts ports;
        std::string why;
        if (!node_ports(g, n, ports, why)) { issue(IssueKind::Error, n.id, why); return; }
        const std::string& kind = n.kind;
        const std::string comp = n.setting("composition", "overwrite");
        const std::vector<Val> in = block_inputs(s, n, ports);
        auto port_named = [&](std::string_view name) -> Val {
            for (std::size_t i = 0; i < ports.inputs.size(); ++i) if (ports.inputs[i].key == name) return in[i];
            return Val{};
        };
        if (kind == "SetAttribute") {
            const std::string attr = n.setting("attribute", "color");
            Val v;
            if (n.setting("source", "slot") == "source") v = read_source(s, attr, n.id);
            else if (n.setting("random", "off") == "off") v = in[0];
            else {
                Val r = random01(s, n.id, 0);
                if (n.setting("random") == "per_component" && in[0].type.width > 1) {
                    std::vector<std::uint32_t> lanes_r;
                    for (std::uint32_t i = 0; i < in[0].type.width; ++i) lanes_r.push_back(random01(s, n.id, i).reg);
                    r = emit(s, O::Construct, {Base::Float, in[0].type.width}, std::move(lanes_r), 0, 0, n.id);
                } else if (in[0].type.width > 1) r = emit(s, O::Convert, {Base::Float, in[0].type.width}, {r.reg}, 0, 0, n.id);
                const Val lo = convert(s, in[0], vector_port(in[0].type.width), Space::None, n.id), hi = convert(s, in[1], vector_port(in[0].type.width), Space::None, n.id);
                v = emit(s, O::Lerp, lo.type, {lo.reg, hi.reg, r.reg}, 0, 0, n.id);
                v.port = in[0].port;
                v.space = in[0].space;
            }
            write_attr(s, attr, v, comp, port_named("blend"), n.id);
            return;
        }
        if (kind == "AttributeFromCurve") {
            const std::string attr = n.setting("attribute", "size");
            const std::string sample = n.setting("sample", "over_life");
            Val t;
            if (sample == "over_life") t = emit(s, O::Div, {Base::Float, 1}, {read_attr(s, "age").reg, read_attr(s, "lifetime").reg}, 0, 0, n.id);
            else if (sample == "by_speed") {
                const Val range = port_named("speed_range");
                const Val sp = emit(s, O::Length, {Base::Float, 1}, {read_attr(s, "velocity").reg}, 0, 0, n.id);
                const Val lo = emit(s, O::Slice, {Base::Float, 1}, {range.reg}, 0, 0, n.id), hi = emit(s, O::Slice, {Base::Float, 1}, {range.reg}, 1, 0, n.id);
                const Val num = emit(s, O::Sub, {Base::Float, 1}, {sp.reg, lo.reg}, 0, 0, n.id), den = emit(s, O::Sub, {Base::Float, 1}, {hi.reg, lo.reg}, 0, 0, n.id);
                t = emit(s, O::Saturate, {Base::Float, 1}, {emit(s, O::Div, {Base::Float, 1}, {num.reg, den.reg}, 0, 0, n.id).reg}, 0, 0, n.id);
            } else if (sample == "custom") t = port_named("sample_time");
            else if (sample == "random_per_particle") t = random01(s, n.id, 0);
            else {
                const Val seed = emit(s, O::ParticleSeed, {Base::Uint, 1}, {});
                const Val frame_time = frame_val(s, emit(frame, O::TotalTime, {Base::Float, 1}, {}));
                const Val mixed = emit(s, O::Convert, {Base::Uint, 1}, {frame_time.reg}, 0, 0, n.id);
                const Val key = emit(s, O::BitXor, {Base::Uint, 1}, {seed.reg, mixed.reg}, 0, 0, n.id);
                t = emit(s, O::Random, {Base::Float, 1}, {key.reg}, hash32(static_cast<std::uint32_t>(core::fnv1a64(n.id)), 9), 0, n.id);
            }
            if (attr == "color") {
                const Val rgba = emit(s, O::SampleGradient, {Base::Float, 4}, {t.reg}, table(n, 0, true), 0, n.id);
                const Val rgb = emit(s, O::Slice, {Base::Float, 3}, {rgba.reg}, 0, 0, n.id), a = emit(s, O::Slice, {Base::Float, 1}, {rgba.reg}, 3, 0, n.id);
                write_attr(s, "color", rgb, comp, port_named("blend"), n.id);
                write_attr(s, "alpha", a, comp, port_named("blend"), n.id);
                return;
            }
            const PortType at = attr_port(attr);
            std::vector<std::uint32_t> parts;
            for (std::uint32_t i = 0; i < std::max(1u, component_count(at)) && i < 4; ++i)
                parts.push_back(emit(s, O::SampleCurve, {Base::Float, 1}, {t.reg}, table(n, static_cast<int>(i), false), 0, n.id).reg);
            Val v = parts.size() == 1 ? Val{parts[0], {Base::Float, 1}} : emit(s, O::Construct, {Base::Float, static_cast<std::uint8_t>(parts.size())}, std::move(parts), 0, 0, n.id);
            write_attr(s, attr, v, comp, port_named("blend"), n.id);
            return;
        }
        if (kind == "AttributeFromMap") {
            const std::string attr = n.setting("attribute", "color");
            const std::string sample = n.setting("sample", "random");
            const std::uint32_t mode = sample == "index" ? 0 : sample == "index_relative" ? 1 : sample == "sequential" ? 2 : sample == "random" ? 3 : 4;
            Val where = sample == "index" ? port_named("index") : sample == "index_relative" ? port_named("relative") : sample == "sequential" ? read_attr(s, "particleId") : random01(s, n.id, 0);
            where = convert(s, where, PortType::Float, Space::None, n.id);
            const PortType at = attr_port(attr);
            Val v = emit(s, O::SampleMap, reg_type(at), {in[0].reg, where.reg}, mode, 0, n.id);
            v = vadd(s, vmul(s, v, in[1], n.id), in[2], n.id);
            write_attr(s, attr, v, comp, port_named("blend"), n.id);
            return;
        }
        if (kind == "InheritSource") {
            const std::string attr = n.setting("attribute", "position");
            write_attr(s, attr, read_source(s, attr, n.id), "overwrite", Val{}, n.id);
            return;
        }
        if (k->category == "Position") {
            const std::string placement = n.setting("placement", "surface");
            const bool mesh_like = kind == "PositionMesh" || kind == "PositionSkinnedMesh";
            const std::uint32_t mode = mesh_like ? (placement == "edge" ? 1u : placement == "surface" ? 2u : 0u)
                                                 : (placement == "volume" ? 1u : placement == "thickness_absolute" ? 2u : placement == "thickness_relative" ? 3u : 0u);
            const bool custom = n.setting("spawn", "random") == "custom";
            Val both;
            if (kind == "PositionSequentialLine" || kind == "PositionSequentialCircle" || kind == "PositionSequentialGrid") {
                const std::uint32_t shape = kind == "PositionSequentialLine" ? 0 : kind == "PositionSequentialCircle" ? 1 : 2;
                const bool by_id = n.setting("index_mode", "particle_id") == "particle_id";
                const std::string wrap = n.setting("wrap", "wrap");
                std::vector<std::uint32_t> args;
                args.push_back(by_id ? read_attr(s, "particleId").reg : port_named("index").reg);
                for (std::size_t i = 0; i < ports.inputs.size(); ++i) if (ports.inputs[i].key != "index") args.push_back(in[i].reg);
                both = emit(s, O::Sequential, {Base::Float, 6}, std::move(args), shape, wrap == "clamp" ? 1u : wrap == "mirror" ? 2u : 0u, n.id);
            } else if (kind == "PositionMesh" || kind == "PositionSkinnedMesh" || kind == "PositionPointCache") {
                const Val index = custom ? convert(s, in[1], PortType::Uint, Space::None, n.id) : emit(s, O::Convert, {Base::Uint, 1}, {emit(s, O::Mul, {Base::Float, 1}, {random01(s, n.id, 0).reg, fconst(s, 16777216.0f).reg}).reg}, 0, 0, n.id);
                const Opcode code = kind == "PositionMesh" ? O::PositionMesh : kind == "PositionSkinnedMesh" ? O::PositionSkinnedMesh : O::PositionPointCache;
                both = emit(s, code, {Base::Float, 6}, {in[0].reg, index.reg}, mode, 0, n.id);
            } else if (kind == "PositionSdf") {
                both = emit(s, O::PositionSdf, {Base::Float, 6}, {in[0].reg, in[1].reg, in[2].reg, random01(s, n.id, 1).reg, random01(s, n.id, 2).reg, random01(s, n.id, 3).reg}, mode, 0, n.id);
            } else if (kind == "PositionDepth") {
                const std::string m = n.setting("mode", "random");
                const Val uv = m == "custom" ? in[1] : emit(s, O::Construct, {Base::Float, 2}, {random01(s, n.id, 1).reg, random01(s, n.id, 2).reg}, 0, 0, n.id);
                const std::string cull = n.setting("cull", "far_plane");
                both = emit(s, O::PositionDepth, {Base::Float, 7}, {uv.reg, in[0].reg, read_attr(s, "particleId").reg}, m == "sequential" ? 1u : 0u, cull == "none" ? 0u : cull == "far_plane" ? 1u : 2u, n.id);
                const Val culled = emit(s, O::CmpGt, {Base::Bool, 1}, {emit(s, O::Slice, {Base::Float, 1}, {both.reg}, 6, 0, n.id).reg, fconst(s, 0.5f).reg}, 0, 0, n.id);
                emit(s, O::Kill, {Base::Float, 0}, {culled.reg}, 0, 0, n.id);
                both = emit(s, O::Slice, {Base::Float, 6}, {both.reg}, 0, 0, n.id);
            } else {
                static const std::map<std::string, std::uint32_t> shapes = {{"PositionSphere", 0}, {"PositionCircle", 1}, {"PositionCone", 2}, {"PositionBox", 3}, {"PositionOrientedBox", 4}, {"PositionLine", 5}, {"PositionTorus", 6}};
                const auto found = shapes.find(kind);
                if (found == shapes.end()) { issue(IssueKind::Error, n.id, kind + " has no shape lowering"); return; }
                const std::uint32_t shape = found->second;
                const Val arc = port_named("arc").reg != kNoRegister ? port_named("arc") : fconst(s, 6.2831855f);
                const Val thickness = port_named("thickness").reg != kNoRegister && mode >= 2 ? port_named("thickness") : fconst(s, 0);
                Val u = randoms3(s, n.id);
                const Val sequencer = port_named(kind == "PositionLine" ? "line_sequencer" : "arc_sequencer");
                if (custom && sequencer.reg != kNoRegister) {
                    const Val seq = sequencer;
                    const Val h = port_named("height_sequencer").reg != kNoRegister ? port_named("height_sequencer") : random01(s, n.id, 2);
                    u = emit(s, O::Construct, {Base::Float, 3}, {seq.reg, h.reg, random01(s, n.id, 3).reg}, 0, 0, n.id);
                }
                const std::uint32_t height = n.setting("height_mode", "base") == "volume" ? 1u : 0u;
                both = emit(s, O::SampleShape, {Base::Float, 6}, {in[0].reg, arc.reg, thickness.reg, u.reg}, shape | (height << 8), mode, n.id);
            }
            Val pos = emit(s, O::Slice, {Base::Float, 3}, {both.reg}, 0, 0, n.id);
            pos.port = PortType::Position;
            pos.space = space;
            Val dir = emit(s, O::Slice, {Base::Float, 3}, {both.reg}, 3, 0, n.id);
            dir.port = PortType::Vector;
            write_attr(s, "position", pos, comp, port_named("blend"), n.id);
            write_attr(s, "direction", dir, "overwrite", Val{}, n.id);
            return;
        }
        if (k->category == "Velocity") {
            Val dir;
            if (kind == "VelocityDirection") {
                const Val blend = port_named("direction_blend");
                const Val cur = read_attr(s, "direction");
                const Val given = convert(s, in[0], PortType::Vector, Space::None, n.id);
                dir = emit(s, O::Normalize, {Base::Float, 3}, {emit(s, O::Lerp, {Base::Float, 3}, {given.reg, cur.reg, emit(s, O::Convert, {Base::Float, 3}, {blend.reg}).reg}, 0, 0, n.id).reg}, 0, 0, n.id);
                write_attr(s, "direction", dir, "overwrite", Val{}, n.id);
                dir = emit(s, O::Mul, {Base::Float, 3}, {dir.reg, emit(s, O::Convert, {Base::Float, 3}, {speed(s, n, in, 1, 2).reg}).reg}, 0, 0, n.id);
            } else if (kind == "VelocityRandom") {
                const Val d = emit(s, O::RandomDirection, {Base::Float, 3}, {random01(s, n.id, 1).reg, random01(s, n.id, 2).reg}, 0, 0, n.id);
                dir = emit(s, O::Mul, {Base::Float, 3}, {d.reg, emit(s, O::Convert, {Base::Float, 3}, {speed(s, n, in, 0, 1).reg}).reg}, 0, 0, n.id);
            } else if (kind == "VelocitySpherical") {
                const Val pos = read_attr(s, "position");
                const Val d = emit(s, O::Normalize, {Base::Float, 3}, {emit(s, O::Sub, {Base::Float, 3}, {pos.reg, in[0].reg}, 0, 0, n.id).reg}, 0, 0, n.id);
                dir = emit(s, O::Mul, {Base::Float, 3}, {d.reg, emit(s, O::Convert, {Base::Float, 3}, {speed(s, n, in, 1, 2).reg}).reg}, 0, 0, n.id);
            } else {
                const Val start = emit(s, O::Slice, {Base::Float, 3}, {in[0].reg}, 0, 0, n.id), end = emit(s, O::Slice, {Base::Float, 3}, {in[0].reg}, 3, 0, n.id);
                const Val axis = emit(s, O::Normalize, {Base::Float, 3}, {emit(s, O::Sub, {Base::Float, 3}, {end.reg, start.reg}).reg}, 0, 0, n.id);
                const Val rel = emit(s, O::Sub, {Base::Float, 3}, {read_attr(s, "position").reg, start.reg}, 0, 0, n.id);
                const Val d = emit(s, O::Normalize, {Base::Float, 3}, {emit(s, O::Cross, {Base::Float, 3}, {axis.reg, rel.reg}, 0, 0, n.id).reg}, 0, 0, n.id);
                dir = emit(s, O::Mul, {Base::Float, 3}, {d.reg, emit(s, O::Convert, {Base::Float, 3}, {speed(s, n, in, 1, 2).reg}).reg}, 0, 0, n.id);
            }
            dir.port = PortType::Vector;
            write_attr(s, "velocity", dir, comp, port_named("blend"), n.id);
            return;
        }
        if (kind == "Gravity") {
            const Val dv = vmul(s, convert(s, in[0], PortType::Vector, Space::None, n.id), dt(s), n.id);
            write_attr(s, "velocity", dv, "add", Val{}, n.id);
            return;
        }
        if (kind == "Force" || kind == "Turbulence" || kind == "VectorFieldForce") {
            Val force;
            if (kind == "Force") force = convert(s, in[0], PortType::Vector, Space::None, n.id);
            else if (kind == "Turbulence") {
                const std::string type = n.setting("noise", "value");
                const Val noise = emit(s, O::FieldNoise, {Base::Float, 3}, {read_attr(s, "position").reg, in[0].reg, in[3].reg, in[4].reg, in[5].reg, in[6].reg},
                                       type == "gradient" ? 1u : type == "cellular" ? 2u : 0u, 0, n.id);
                force = vmul(s, noise, in[1], n.id);
            } else {
                const Val field = emit(s, O::SampleVectorField, {Base::Float, 3}, {in[0].reg, in[1].reg, read_attr(s, "position").reg}, n.setting("encoding", "signed") == "signed" ? 1u : 0u, 0, n.id);
                force = vmul(s, field, in[2], n.id);
            }
            const Val drag = kind == "Force" ? in[1] : kind == "Turbulence" ? in[2] : in[3];
            const bool relative = n.setting("mode", kind == "Force" ? "absolute" : "relative") == "relative";
            const Val vel = read_attr(s, "velocity");
            const Val mass = read_attr(s, "mass");
            if (relative) {
                const Val rate = emit(s, O::Min, {Base::Float, 1}, {emit(s, O::Div, {Base::Float, 1}, {emit(s, O::Mul, {Base::Float, 1}, {drag.reg, dt(s).reg}).reg, mass.reg}).reg, fconst(s, 1).reg}, 0, 0, n.id);
                const Val diff = emit(s, O::Sub, {Base::Float, 3}, {force.reg, vel.reg}, 0, 0, n.id);
                write_attr(s, "velocity", vmul(s, diff, rate, n.id), "add", Val{}, n.id);
            } else {
                const Val accel = vmul(s, force, emit(s, O::Div, {Base::Float, 1}, {dt(s).reg, mass.reg}, 0, 0, n.id), n.id);
                write_attr(s, "velocity", accel, "add", Val{}, n.id);
            }
            return;
        }
        if (kind == "LinearDrag") {
            Val amount = emit(s, O::Mul, {Base::Float, 1}, {in[0].reg, dt(s).reg}, 0, 0, n.id);
            if (n.setting_flag("use_mass", true)) amount = emit(s, O::Div, {Base::Float, 1}, {amount.reg, read_attr(s, "mass").reg}, 0, 0, n.id);
            if (n.setting_flag("use_size")) { const Val sz = read_attr(s, "size"); amount = emit(s, O::Mul, {Base::Float, 1}, {amount.reg, emit(s, O::Mul, {Base::Float, 1}, {sz.reg, sz.reg}).reg}, 0, 0, n.id); }
            const Val f = emit(s, O::Max, {Base::Float, 1}, {emit(s, O::Sub, {Base::Float, 1}, {fconst(s, 1).reg, amount.reg}).reg, fconst(s, 0).reg}, 0, 0, n.id);
            write_attr(s, "velocity", f, "multiply", Val{}, n.id);
            return;
        }
        if (kind == "ConformToSphere" || kind == "ConformToSdf") {
            const bool sdf = kind == "ConformToSdf";
            const std::size_t b = sdf ? 2 : 1;
            const Val params = emit(s, O::Construct, {Base::Float, 4}, {in[b].reg, in[b + 1].reg, in[b + 2].reg, in[b + 3].reg}, 0, 0, n.id);
            const Val handle = sdf ? in[0] : constant(s, {Base::Uint, 1}, {0});
            const Val shape = sdf ? in[1] : in[0];
            Val v = emit(s, O::Conform, {Base::Float, 3}, {read_attr(s, "position").reg, read_attr(s, "velocity").reg, shape.reg, params.reg, dt(s).reg, handle.reg}, sdf ? 1u : 0u, 0, n.id);
            v.port = PortType::Vector;
            write_attr(s, "velocity", v, "overwrite", Val{}, n.id);
            return;
        }
        if (k->category == "Collision" && kind.rfind("Kill", 0) != 0) {
            static const std::map<std::string, std::uint32_t> shapes = {{"CollidePlane", 0}, {"CollideSphere", 1}, {"CollideBox", 2}, {"CollideCone", 3}, {"CollideSdf", 4}, {"CollideDepth", 5}};
            const auto found = shapes.find(kind);
            if (found == shapes.end()) { issue(IssueKind::Error, n.id, kind + " has no collision lowering"); return; }
            const std::uint32_t shape = found->second;
            const std::size_t base = kind == "CollideSdf" ? 2 : 1;
            const std::string radius_mode = n.setting("radius_mode", "none");
            Val radius = radius_mode == "custom" ? in[base + 3] : radius_mode == "from_size" ? emit(s, O::Mul, {Base::Float, 1}, {read_attr(s, "size").reg, fconst(s, 0.5f).reg}, 0, 0, n.id) : fconst(s, 0);
            const Val shape_val = kind == "CollideSdf" ? in[1] : in[0];
            const Val handle = kind == "CollideSdf" ? in[0] : constant(s, {Base::Uint, 1}, {0});
            const Val params = emit(s, O::Construct, {Base::Float, 4}, {in[base].reg, in[base + 1].reg, radius.reg, random01(s, n.id, 1).reg}, 0, 0, n.id);
            const std::uint32_t flags = (n.setting("mode", "solid") == "inverted" ? 1u : 0u) | (n.setting_flag("rough_surface") ? 2u : 0u);
            const Val pos = read_attr(s, "position"), vel = read_attr(s, "velocity");
            const Val out = emit(s, O::Collide, {Base::Float, 10}, {pos.reg, vel.reg, shape_val.reg, params.reg, dt(s).reg, handle.reg}, shape, flags, n.id);
            Val np = emit(s, O::Slice, {Base::Float, 3}, {out.reg}, 0, 0, n.id), nv = emit(s, O::Slice, {Base::Float, 3}, {out.reg}, 3, 0, n.id);
            Val normal = emit(s, O::Slice, {Base::Float, 3}, {out.reg}, 6, 0, n.id);
            const Val hit = emit(s, O::CmpGt, {Base::Bool, 1}, {emit(s, O::Slice, {Base::Float, 1}, {out.reg}, 9, 0, n.id).reg, fconst(s, 0.5f).reg}, 0, 0, n.id);
            np.port = PortType::Position; np.space = space; nv.port = PortType::Vector; normal.port = PortType::Direction;
            write_attr(s, "position", np, "overwrite", Val{}, n.id);
            write_attr(s, "velocity", nv, "overwrite", Val{}, n.id);
            const Val one = emit(s, O::Select, {Base::Uint, 1}, {hit.reg, constant(s, {Base::Uint, 1}, {1}).reg, constant(s, {Base::Uint, 1}, {0}).reg}, 0, 0, n.id);
            if (needs_collision) {
                write_attr(s, "collisionCount", one, "add", Val{}, n.id);
                write_attr(s, "collisionPosition", emit(s, O::Select, {Base::Float, 3}, {hit.reg, np.reg, read_attr(s, "collisionPosition").reg}, 0, 0, n.id), "overwrite", Val{}, n.id);
                write_attr(s, "collisionNormal", emit(s, O::Select, {Base::Float, 3}, {hit.reg, normal.reg, read_attr(s, "collisionNormal").reg}, 0, 0, n.id), "overwrite", Val{}, n.id);
            }
            const Val loss = in[base + 2];
            if (!(s.s->ops[loss.reg].code == O::Const && p.constants[s.s->ops[loss.reg].imm].value[0] == 0.0)) {
                const Val add = emit(s, O::Mul, {Base::Float, 1}, {loss.reg, read_attr(s, "lifetime").reg}, 0, 0, n.id);
                const Val zero = fconst(s, 0);
                write_attr(s, "age", emit(s, O::Select, {Base::Float, 1}, {hit.reg, add.reg, zero.reg}, 0, 0, n.id), "add", Val{}, n.id);
            }
            s.collided = s.collided.reg == kNoRegister ? hit : emit(s, O::Or, {Base::Bool, 1}, {s.collided.reg, hit.reg}, 0, 0, n.id);
            return;
        }
        if (kind == "KillBox" || kind == "KillSphere") {
            Val inside = emit(s, O::Inside, {Base::Bool, 1}, {in[0].reg, read_attr(s, "position").reg}, kind == "KillBox" ? 2u : 1u, 0, n.id);
            if (n.setting("mode", "solid") == "inverted") inside = emit(s, O::Not, {Base::Bool, 1}, {inside.reg}, 0, 0, n.id);
            emit(s, O::Kill, {Base::Float, 0}, {inside.reg}, 0, 0, n.id);
            return;
        }
        if (k->category == "Trigger") {
            trigger(s, n, in);
            return;
        }
        if (kind == "Orient") {
            const std::string mode = n.setting("mode", "face_camera_plane");
            if (mode == "face_camera_plane" || mode == "face_camera_position" || mode == "along_velocity") { alignment = mode; oriented = true; return; }
            orient(s, mode, n.setting("axes", "zy"), in.empty() ? fconst(s, 0) : in[0], in.size() > 1 ? in[1] : fconst(s, 0), n.id);
            return;
        }
        if (kind == "ShaderGraphProperty") {
            // a frame value, as every input of an output's own: the material's property block takes it once a frame
            if (lowering == nullptr) { issue(IssueKind::Error, n.id, kind + " sits in an output only"); return; }
            const std::vector<std::uint32_t> regs = frame_inputs(n);
            PortType t = PortType::Float;
            (void)port_type_from_name(n.setting("type", "float"), t);
            lowering->shader_values.push_back(ShaderValue{n.id, n.setting("reference", "_Color"), t, regs.empty() ? kNoRegister : regs[0]});
            return;
        }
        if (kind == "CameraFade") {
            const Val camera = camera_position(s, n.id);
            const Val f = emit(s, O::CameraFade, {Base::Float, 1}, {read_attr(s, "position").reg, camera.reg, emit(s, O::Construct, {Base::Float, 2}, {in[0].reg, in[1].reg}).reg}, 0, 0, n.id);
            const std::string fade = n.setting("fade", "alpha");
            if (fade != "color") write_attr(s, "alpha", f, "multiply", Val{}, n.id);
            if (fade != "alpha") write_attr(s, "color", f, "multiply", Val{}, n.id);
            if (n.setting_flag("cull", true)) emit(s, O::Cull, {Base::Float, 0}, {emit(s, O::CmpLe, {Base::Bool, 1}, {f.reg, fconst(s, 0).reg}, 0, 0, n.id).reg}, 0, 0, n.id);
            return;
        }
        if (kind == "FlipbookPlayer") {
            if (n.setting("mode", "constant") == "curve") {
                const Val t = emit(s, O::Div, {Base::Float, 1}, {read_attr(s, "age").reg, read_attr(s, "lifetime").reg}, 0, 0, n.id);
                write_attr(s, "texIndex", emit(s, O::SampleCurve, {Base::Float, 1}, {t.reg}, table(n, 1, false), 0, n.id), "overwrite", Val{}, n.id);
            } else if (ctx == ContextKind::Update) {
                write_attr(s, "texIndex", emit(s, O::Mul, {Base::Float, 1}, {in[0].reg, dt(s).reg}, 0, 0, n.id), "add", Val{}, n.id);
            } else {
                write_attr(s, "texIndex", emit(s, O::Mul, {Base::Float, 1}, {in[0].reg, read_attr(s, "age").reg}, 0, 0, n.id), "overwrite", Val{}, n.id);
            }
            return;
        }
        issue(IssueKind::Error, n.id, kind + " has no lowering in " + std::string(context_kind_name(ctx)));
    }

    std::string alignment;
    bool oriented = false;  // an Orient block of this output decided the alignment
    OutputProgram* lowering = nullptr;  // the output whose blocks lower

    // Orient's axes into axisX, axisY and axisZ for the record; a fixed axis turns to each view's camera in the expansion
    void orient(Sec& s, const std::string mode, const std::string& axes_name, Val a, Val b, const std::string& node) {
        const std::uint32_t m = mode == "fixed_axis" ? 0u : mode == "look_at_position" ? 1u : 2u;
        alignment = m == 0u ? "fixed_axis" : "axes";
        oriented = true;
        static const std::map<std::string, std::uint32_t> axes = {{"zy", 0}, {"yz", 1}, {"zx", 2}, {"xz", 3}, {"xy", 4}, {"yx", 5}};
        const Val camera = camera_position(s, node);
        const Val out = emit(s, O::Orient, {Base::Float, 9}, {read_attr(s, "position").reg, read_attr(s, "velocity").reg, a.reg, b.reg, camera.reg}, m, axes.count(axes_name) != 0 ? axes.find(axes_name)->second : 0u, node);
        write_attr(s, "axisX", emit(s, O::Slice, {Base::Float, 3}, {out.reg}, 0, 0, node), "overwrite", Val{}, node);
        write_attr(s, "axisY", emit(s, O::Slice, {Base::Float, 3}, {out.reg}, 3, 0, node), "overwrite", Val{}, node);
        write_attr(s, "axisZ", emit(s, O::Slice, {Base::Float, 3}, {out.reg}, 6, 0, node), "overwrite", Val{}, node);
    }

    // the main camera's position in the system's space
    Val camera_position(Sec& s, const std::string& node) {
        Val c = frame_val(s, emit(frame, O::Camera, {Base::Float, 3}, {}, 0));
        c.port = PortType::Position;
        c.space = Space::World;
        return space == Space::World ? c : change_space(s, c, Space::World, space, PortType::Position, node);
    }

    void trigger(Sec& s, const Node& n, const std::vector<Val>& in) {
        const FlowEdge* f = nullptr;
        for (const FlowEdge& e : g.flow) if (e.from_node == n.id) f = &e;
        if (f == nullptr) { issue(IssueKind::Warning, n.id, "the trigger feeds no GPUEvent"); return; }
        std::string child_init;
        for (const FlowEdge& e : g.flow) if (e.from_node == f->to_node) child_init = e.to_node;
        if (child_init.empty() || system_of_init.count(child_init) == 0) { issue(IssueKind::Warning, n.id, "the GPUEvent feeds no Initialize"); return; }
        EventOutput ev;
        ev.trigger = n.id;
        ev.gpu_event = f->to_node;
        ev.child = system_of_init[child_init];
        ev.attributes = p.systems[ev.child].source_attributes;
        if (const Node* gn = g.find_node(f->to_node)) {
            NodePorts gp;
            std::string why;
            if (node_ports(g, *gn, gp, why) && !gp.inputs.empty()) ev.count_reg = input(frame, *gn, gp, 0).reg;
        }
        Val count = in.empty() ? constant(s, {Base::Uint, 1}, {1}) : in[0];
        Val cond = constant(s, {Base::Bool, 1}, {1});
        const std::string& kind = n.kind;
        if (kind == "TriggerEventOnDie") { pending_die.push_back(n.id); }
        else if (kind == "TriggerEventOnCollide") cond = s.collided.reg != kNoRegister ? s.collided : constant(s, {Base::Bool, 1}, {0});
        else if (kind == "TriggerEventRate") {
            const Val rate = in[0];
            Val now, before;
            if (n.setting("mode", "over_time") == "over_time") {
                const Val age = read_attr(s, "age");
                now = emit(s, O::Floor, {Base::Float, 1}, {emit(s, O::Mul, {Base::Float, 1}, {age.reg, rate.reg}).reg}, 0, 0, n.id);
                before = emit(s, O::Floor, {Base::Float, 1}, {emit(s, O::Mul, {Base::Float, 1}, {emit(s, O::Sub, {Base::Float, 1}, {age.reg, dt(s).reg}).reg, rate.reg}).reg}, 0, 0, n.id);
                count = emit(s, O::Convert, {Base::Uint, 1}, {emit(s, O::Sub, {Base::Float, 1}, {now.reg, before.reg}).reg}, 0, 0, n.id);
            } else {
                const Val dist = emit(s, O::Mul, {Base::Float, 1}, {emit(s, O::Length, {Base::Float, 1}, {read_attr(s, "velocity").reg}).reg, dt(s).reg}, 0, 0, n.id);
                const Val expected = emit(s, O::Add, {Base::Float, 1}, {emit(s, O::Mul, {Base::Float, 1}, {dist.reg, rate.reg}).reg, random01(s, n.id, 1).reg}, 0, 0, n.id);
                count = emit(s, O::Convert, {Base::Uint, 1}, {emit(s, O::Floor, {Base::Float, 1}, {expected.reg}).reg}, 0, 0, n.id);
            }
        }
        const std::uint32_t index = static_cast<std::uint32_t>(sys->events.size());
        sys->events.push_back(std::move(ev));
        if (kind == "TriggerEventOnDie") { die_events[n.id] = {index, count.reg}; return; }
        emit_trigger(s, index, count, cond, n.id);
    }
    std::vector<std::string> pending_die;
    std::map<std::string, std::pair<std::uint32_t, std::uint32_t>> die_events;
    void emit_trigger(Sec& s, std::uint32_t index, Val count, Val cond, const std::string& node) {
        std::vector<std::uint32_t> args = {convert(s, count, PortType::Uint, Space::None, node).reg, cond.reg};
        for (const std::string& a : sys->events[index].attributes) args.push_back(read_attr(s, a).reg);
        if (args.size() > 18) { issue(IssueKind::Error, node, "a GPU event carries at most 16 source attributes"); args.resize(18); }
        emit(s, O::TriggerEvent, {Base::Float, 0}, std::move(args), index, 0, node);
    }

    // ---- per-section helpers ----
    std::vector<std::uint32_t> frame_inputs(const Node& n) {
        std::vector<std::uint32_t> out;
        NodePorts ports;
        std::string why;
        if (!node_ports(g, n, ports, why)) return out;
        for (std::size_t i = 0; i < ports.inputs.size(); ++i) {
            const PortType t = ports.inputs[i].type;
            if (t == PortType::Curve || t == PortType::Gradient) { out.push_back(kNoRegister); continue; }
            out.push_back(input(frame, n, ports, static_cast<int>(i)).reg);
        }
        return out;
    }
};

// removes ops whose results nobody reads and that have no effect, then renumbers the registers
void compact(Section& s) {
    const std::size_t n = s.ops.size();
    std::vector<bool> live(n, false);
    auto effect = [](Opcode c) { return c == O::StoreAttribute || c == O::Kill || c == O::Cull || c == O::TriggerEvent || c == O::WriteRecord; };
    for (std::size_t i = n; i-- > 0;) {
        if (effect(s.ops[i].code)) live[i] = true;
        if (live[i]) for (const std::uint32_t a : s.ops[i].args) if (a < n) live[a] = true;
    }
    std::vector<std::uint32_t> remap(n, kNoRegister);
    std::vector<Op> out;
    for (std::size_t i = 0; i < n; ++i) {
        if (!live[i]) continue;
        remap[i] = static_cast<std::uint32_t>(out.size());
        Op op = std::move(s.ops[i]);
        for (std::uint32_t& a : op.args) a = remap[a];
        out.push_back(std::move(op));
    }
    s.ops = std::move(out);
}

Value section_json(const Section& s) {
    Array ops;
    for (const Op& op : s.ops) {
        Array o;
        o.emplace_back(op_info(op.code).name);
        o.emplace_back(std::string(base_name(op.type.base)) + "x" + std::to_string(op.type.width));
        Array args;
        for (const std::uint32_t a : op.args) args.emplace_back(static_cast<std::int64_t>(a));
        o.emplace_back(std::move(args));
        o.emplace_back(static_cast<std::int64_t>(op.imm));
        o.emplace_back(static_cast<std::int64_t>(op.imm2));
        o.emplace_back(op.node);
        ops.emplace_back(std::move(o));
    }
    return Value(std::move(ops));
}
Value regs_json(const std::vector<std::uint32_t>& v) {
    Array a;
    for (const std::uint32_t r : v) a.emplace_back(static_cast<std::int64_t>(r));
    return Value(std::move(a));
}
Value strings_json(const std::vector<std::string>& v) {
    Array a;
    for (const std::string& s : v) a.emplace_back(s);
    return Value(std::move(a));
}
Value number(double d) {
    const double c = canonical_number(d);
    if (c == std::floor(c) && std::fabs(c) <= 9007199254740992.0) return Value(static_cast<std::int64_t>(c));
    return Value(c);
}

std::uint32_t width_of(PropertyType t) {
    switch (t) {
        case PropertyType::Curve: case PropertyType::Gradient: return 0;
        default: return std::max<std::uint32_t>(1, component_count(property_port_type(t)));
    }
}

// first fit of widths into float4 rows
std::pair<std::uint32_t, std::uint32_t> first_fit(std::vector<std::uint32_t>& used, std::uint32_t width) {
    if (width > 4) {
        const std::uint32_t row = static_cast<std::uint32_t>(used.size());
        for (std::uint32_t i = 0; i < (width + 3) / 4; ++i) used.push_back(4);
        return {row, 0};
    }
    for (std::uint32_t r = 0; r < used.size(); ++r)
        if (used[r] + width <= 4) { const std::uint32_t lane = used[r]; used[r] += width; return {r, lane}; }
    used.push_back(width);
    return {static_cast<std::uint32_t>(used.size() - 1), 0};
}

}  // namespace

Value Program::to_json() const {
    Object o;
    o.emplace_back("format", Value("jage-vfxgraph-program"));
    o.emplace_back("compiler", Value(static_cast<std::int64_t>(kCompilerVersion)));
    o.emplace_back("effect", Value(effect));
    char key_text[33];
    static constexpr char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        key_text[i] = kHex[(key.high >> (60 - 4 * i)) & 15u];
        key_text[16 + i] = kHex[(key.low >> (60 - 4 * i)) & 15u];
    }
    key_text[32] = '\0';
    o.emplace_back("key", Value(std::string(key_text)));
    Array consts;
    for (const Constant& c : constants) {
        Array v;
        for (const double d : c.value) v.push_back(number(d));
        consts.emplace_back(Array{Value(std::string(base_name(c.type.base)) + "x" + std::to_string(c.type.width)), Value(std::move(v))});
    }
    o.emplace_back("constants", Value(std::move(consts)));
    o.emplace_back("assets", strings_json(assets));
    Array asset_type_names;
    for (const PortType t : asset_types) asset_type_names.emplace_back(std::string(port_type_name(t)));
    o.emplace_back("asset_types", Value(std::move(asset_type_names)));
    Object props;
    Array plist;
    for (const PropertySlot& s : properties.properties)
        plist.emplace_back(Object{{"id", Value(s.id)}, {"name", Value(s.name)}, {"type", Value(property_type_name(s.type))}, {"slot", Value(static_cast<std::int64_t>(s.slot))},
                                  {"lane", Value(static_cast<std::int64_t>(s.lane))}, {"width", Value(static_cast<std::int64_t>(s.width))}, {"table", Value(static_cast<std::int64_t>(s.table))}});
    Array flist;
    for (const FrameValue& f : properties.frame_values)
        flist.emplace_back(Object{{"reg", Value(static_cast<std::int64_t>(f.reg))}, {"slot", Value(static_cast<std::int64_t>(f.slot))}, {"lane", Value(static_cast<std::int64_t>(f.lane))}, {"width", Value(static_cast<std::int64_t>(f.width))}});
    props.emplace_back("properties", Value(std::move(plist)));
    props.emplace_back("frame_values", Value(std::move(flist)));
    props.emplace_back("slots", Value(static_cast<std::int64_t>(properties.slots)));
    o.emplace_back("property_block", Value(std::move(props)));
    o.emplace_back("frame", section_json(frame));
    Array tl;
    for (const Table& t : tables) {
        Array samples;
        for (const float f : t.samples) samples.push_back(number(static_cast<double>(f)));
        tl.emplace_back(Object{{"gradient", Value(t.gradient)}, {"property", Value(t.property)}, {"node", Value(t.node)}, {"bound", number(static_cast<double>(t.bound))}, {"samples", Value(std::move(samples))}});
    }
    o.emplace_back("tables", Value(std::move(tl)));
    Array sp;
    for (const SpawnProgram& s : spawners) {
        Array blocks;
        for (const SpawnBlock& b : s.blocks)
            blocks.emplace_back(Object{{"node", Value(b.node)}, {"kind", Value(b.kind)}, {"attribute", Value(b.attribute)}, {"settings", b.settings}, {"inputs", regs_json(b.inputs)}});
        sp.emplace_back(Object{{"node", Value(s.node)}, {"kind", Value(s.kind)}, {"settings", s.settings}, {"inputs", regs_json(s.inputs)}, {"blocks", Value(std::move(blocks))},
                               {"starts", strings_json(s.starts)}, {"stops", strings_json(s.stops)}, {"targets", strings_json(s.targets)}});
    }
    o.emplace_back("spawners", Value(std::move(sp)));
    Array sys;
    for (const SystemProgram& s : systems) {
        Object so;
        so.emplace_back("initialize", Value(s.initialize));
        so.emplace_back("update", Value(s.update));
        so.emplace_back("name", Value(s.name));
        so.emplace_back("settings", s.settings);
        so.emplace_back("inputs", regs_json(s.inputs));
        so.emplace_back("space", Value(space_name(s.space)));
        so.emplace_back("capacity", Value(static_cast<std::int64_t>(s.capacity)));
        Array layout;
        for (const StoredAttribute& a : s.layout.attributes)
            layout.emplace_back(Object{{"name", Value(a.name)}, {"type", Value(std::string(base_name(a.type.base)) + "x" + std::to_string(a.type.width))},
                                       {"row", Value(static_cast<std::int64_t>(a.row))}, {"lane", Value(static_cast<std::int64_t>(a.lane))}});
        so.emplace_back("layout", Value(Object{{"attributes", Value(std::move(layout))}, {"rows", Value(static_cast<std::int64_t>(s.layout.rows))}}));
        so.emplace_back("initialize_ops", section_json(s.initialize_ops));
        so.emplace_back("update_ops", section_json(s.update_ops));
        Array outs;
        for (const OutputProgram& op : s.outputs) {
            Array values;
            for (const ShaderValue& sv : op.shader_values)
                values.emplace_back(Object{{"node", Value(sv.node)}, {"reference", Value(sv.reference)}, {"type", Value(std::string(port_type_name(sv.type)))}, {"reg", Value(static_cast<std::int64_t>(sv.reg))}});
            outs.emplace_back(Object{{"node", Value(op.node)}, {"kind", Value(op.kind)}, {"settings", op.settings}, {"alignment", Value(op.alignment)}, {"inputs", regs_json(op.inputs)},
                                     {"shader_values", Value(std::move(values))}, {"ops", section_json(op.ops)}});
        }
        so.emplace_back("outputs", Value(std::move(outs)));
        so.emplace_back("source_attributes", strings_json(s.source_attributes));
        Array evs;
        for (const EventOutput& e : s.events)
            evs.emplace_back(Object{{"trigger", Value(e.trigger)}, {"gpu_event", Value(e.gpu_event)}, {"child", Value(static_cast<std::int64_t>(e.child))},
                                    {"count_reg", Value(static_cast<std::int64_t>(e.count_reg == kNoRegister ? -1 : static_cast<std::int64_t>(e.count_reg)))}, {"attributes", strings_json(e.attributes)}});
        so.emplace_back("events", Value(std::move(evs)));
        so.emplace_back("immortal", Value(s.immortal));
        so.emplace_back("max_lifetime", number(s.max_lifetime));
        Array tiers;
        for (const TierOverride& t : s.tiers) tiers.emplace_back(Object{{"row", Value(t.row)}, {"node", Value(t.node)}, {"settings", t.settings}});
        so.emplace_back("tiers", Value(std::move(tiers)));
        sys.emplace_back(std::move(so));
    }
    o.emplace_back("systems", Value(std::move(sys)));
    o.emplace_back("stop_finite", Value(stop_finite));
    o.emplace_back("stop_bound", number(stop_bound));
    o.emplace_back("emission_bound", number(emission_bound));
    o.emplace_back("lifetime_chain", number(lifetime_chain));
    o.emplace_back("issues", issues_json(issues));
    return Value(std::move(o));
}

std::string Program::write() const { return core::json::write(to_json()); }

bool compile(const Graph& doc, const CompileOptions& options, Program& p) {
    p = Program{};
    p.effect = doc.name;
    p.key = derivation_key(doc, options);
    ValidateOptions vo;
    vo.profile = options.profile;
    vo.subgraphs = options.subgraphs;
    std::vector<Issue> issues = validate(doc, vo);
    std::string error;
    if (!check(doc, error)) {
        p.issues = std::move(issues);
        return false;
    }
    if (doc.kind != GraphKind::Effect) {
        issues.push_back(Issue{IssueKind::Error, {}, "a sub-graph compiles inside the effect that uses it", {}, -1, {}});
        p.issues = std::move(issues);
        return false;
    }
    // a sub-graph that does not resolve is an error of the compile, a warning of validate without a resolver
    Graph flat;
    std::vector<Issue> flat_issues;
    (void)flatten(doc, options.subgraphs, flat, flat_issues);
    for (Issue& i : flat_issues) issues.push_back(std::move(i));
    Compiler c(flat, doc, p, issues);
    if (!c.rank()) {
        std::sort(issues.begin(), issues.end(), [](const Issue& a, const Issue& b) { return std::tie(a.node, a.kind, a.message) < std::tie(b.node, b.kind, b.message); });
        p.issues = std::move(issues);
        return false;
    }
    // pre-scan: does anything read age
    for (const Node& n : flat.nodes) {
        if (n.kind == "AgeOverLifetime" || n.kind == "FlipbookPlayer" || (n.kind == "GetAttribute" && n.setting("attribute") == "age") || (n.kind == "AttributeFromCurve" && n.setting("sample", "over_life") == "over_life") ||
            (n.kind == "TriggerEventRate" && n.setting("mode", "over_time") == "over_time"))
            c.needs_age = true;
        if (n.kind == "GetAttribute" && n.setting("attribute").rfind("collision", 0) == 0) c.needs_collision = true;
    }
    for (const Property& prop : flat.properties) p.properties.properties.push_back(PropertySlot{prop.id, prop.name, prop.type, 0, 0, width_of(prop.type), -1});
    for (std::size_t i = 0; i < flat.properties.size(); ++i) {
        const Property& prop = flat.properties[i];
        if (prop.type == PropertyType::Curve || prop.type == PropertyType::Gradient) {
            Table t;
            t.gradient = prop.type == PropertyType::Gradient;
            t.property = prop.id;
            t.node = "property." + prop.id;
            t.samples = t.gradient ? sample_gradient_table(prop.value.gradient) : sample_curve_table(prop.value.curve);
            t.bound = t.gradient ? gradient_table_bound(prop.value.gradient) : curve_table_bound(prop.value.curve);
            p.properties.properties[i].table = static_cast<std::int32_t>(p.tables.size());
            p.tables.push_back(std::move(t));
        }
    }
    // systems in document order; lowered children first so a trigger knows its child's source attributes
    const std::vector<SystemInfo> infos = systems(flat);
    for (std::size_t i = 0; i < infos.size(); ++i) {
        SystemProgram s;
        s.initialize = infos[i].initialize;
        s.update = infos[i].update;
        const Node* init = flat.find_node(s.initialize);
        s.name = init->setting("system").empty() ? s.initialize : init->setting("system");
        s.settings = init->settings;
        (void)space_from_name(init->setting("space", "local"), s.space);
        s.capacity = static_cast<std::uint32_t>(std::max(1.0, init->setting_number("capacity", 1024)));
        if (init->setting("data", "particles") == "strips") {
            const std::uint64_t strips = static_cast<std::uint64_t>(std::clamp(init->setting_number("strip_count", 1), 1.0, 16777216.0));
            const std::uint64_t points = static_cast<std::uint64_t>(std::clamp(init->setting_number("points_per_strip", 64), 2.0, 65536.0));
            const std::uint64_t total = strips * points;
            if (total > 16777216u) issues.push_back(Issue{IssueKind::Error, s.initialize, "strip_count times points_per_strip is " + std::to_string(total) + ", above the capacity limit of 16777216", {}, -1, "strip_count"});
            s.capacity = static_cast<std::uint32_t>(std::min<std::uint64_t>(total, 16777216u));
            for (const TierOverride& tier : flat.tiers) if (tier.node == s.initialize) {
                const auto* cap = tier.settings.find("capacity");
                if (!cap || !cap->is_number()) continue;
                const auto n = static_cast<std::uint64_t>(cap->as_int());
                if (n % strips || n / strips < 2)
                    issues.push_back(Issue{IssueKind::Error, s.initialize, tier.row + " capacity must give each strip the same number of points, at least two", {}, -1, "capacity"});
            }
        } else {
            for (const auto& id : infos[i].outputs) if (const Node* node = flat.find_node(id); node && node->kind == "OutputStripQuad")
                issues.push_back(Issue{IssueKind::Error, id, "a strip output needs a strip system", {}, -1, "data"});
        }
        for (const TierOverride& t : flat.tiers) {
            if (t.node == s.initialize || std::find(infos[i].outputs.begin(), infos[i].outputs.end(), t.node) != infos[i].outputs.end()) s.tiers.push_back(t);
        }
        c.system_of_init[s.initialize] = static_cast<std::uint32_t>(i);
        p.systems.push_back(std::move(s));
    }
    std::vector<std::vector<std::uint32_t>> children(infos.size());
    for (std::size_t i = 0; i < infos.size(); ++i)
        if (const Context* u = flat.find_context(infos[i].update))
            for (const std::string& b : u->blocks)
                for (const FlowEdge& e : flat.flow)
                    if (e.from_node == b)
                        for (const FlowEdge& e2 : flat.flow)
                            if (e2.from_node == e.to_node && c.system_of_init.count(e2.to_node) != 0) children[i].push_back(c.system_of_init[e2.to_node]);
    std::vector<std::uint32_t> order;
    std::vector<int> state(infos.size(), 0);
    std::function<void(std::uint32_t)> visit = [&](std::uint32_t i) {
        if (state[i] != 0) return;
        state[i] = 1;
        for (const std::uint32_t ch : children[i]) visit(ch);
        state[i] = 2;
        order.push_back(i);
    };
    for (std::uint32_t i = 0; i < infos.size(); ++i) visit(i);

    for (const std::uint32_t si : order) {
        const SystemInfo& info = infos[si];
        SystemProgram& sys = p.systems[si];
        c.sys = &sys;
        c.sys_index = si;
        c.space = sys.space;
        c.attr_ids.clear();
        c.attr_names.clear();
        c.pending_die.clear();
        c.die_events.clear();
        const Node* init = flat.find_node(info.initialize);
        sys.inputs = c.frame_inputs(*init);
        // Initialize
        Sec si_sec;
        si_sec.s = &sys.initialize_ops;
        si_sec.kind = SectionKind::Initialize;
        if (const Context* ctx = flat.find_context(info.initialize))
            for (const std::string& b : ctx->blocks) if (const Node* bn = flat.find_node(b)) c.block(si_sec, *bn, ContextKind::Initialize);
        const bool mortal = si_sec.written.count("lifetime") != 0;
        // Update
        Sec su;
        su.s = &sys.update_ops;
        su.kind = SectionKind::Update;
        const Node* upd = info.update.empty() ? nullptr : flat.find_node(info.update);
        if (upd != nullptr) {
            // a mortal system's age is state, so the bounds see every way the Update changes it
            if (mortal) (void)c.read_attr(su, "age");
            if (const Context* ctx = flat.find_context(info.update))
                for (const std::string& b : ctx->blocks) if (const Node* bn = flat.find_node(b)) c.block(su, *bn, ContextKind::Update);
            const std::set<std::string> written = [&] { std::set<std::string> w = si_sec.written; w.insert(su.written.begin(), su.written.end()); return w; }();
            if (upd->setting_flag("update_position", true) && written.count("velocity") != 0) {
                const Val v = c.read_attr(su, "velocity");
                c.write_attr(su, "position", c.vmul(su, v, c.dt(su), {}), "add", Val{}, {});
            }
            if (upd->setting_flag("update_rotation", true) && written.count("angularVelocity") != 0) {
                const Val v = c.read_attr(su, "angularVelocity");
                c.write_attr(su, "angle", c.vmul(su, v, c.dt(su), {}), "add", Val{}, {});
            }
            if (upd->setting_flag("age_particles", true) && (mortal || c.needs_age)) c.write_attr(su, "age", c.dt(su), "add", Val{}, {});
            if (upd->setting_flag("reap_particles", true) && mortal) {
                const Val dead = c.emit(su, O::CmpGe, {Base::Bool, 1}, {c.read_attr(su, "age").reg, c.read_attr(su, "lifetime").reg});
                c.emit(su, O::Kill, {Base::Float, 0}, {dead.reg}, 0, 0, {});
            }
            for (const std::string& id : c.pending_die) {
                const auto& [index, count_reg] = c.die_events[id];
                const Val died = c.emit(su, O::Not, {Base::Bool, 1}, {c.read_attr(su, "alive").reg});
                Val count{count_reg, {Base::Uint, 1}, PortType::Uint};
                const Op& cop = sys.update_ops.ops[count_reg];
                count.type = cop.type;
                c.emit_trigger(su, index, count, died, id);
            }
        }
        // outputs
        for (const std::string& oid : info.outputs) {
            const Node* on = flat.find_node(oid);
            OutputProgram out;
            out.node = oid;
            out.kind = on->kind;
            out.settings = on->settings;
            out.inputs = c.frame_inputs(*on);
            c.alignment = on->setting("orientation", "face_camera_plane");
            c.oriented = false;
            c.lowering = &out;
            Sec so;
            so.s = &out.ops;
            so.kind = SectionKind::Output;
            if (const Context* ctx = flat.find_context(oid))
                for (const std::string& b : ctx->blocks) if (const Node* bn = flat.find_node(b)) c.block(so, *bn, on->kind == "OutputQuad" ? ContextKind::OutputQuad : on->kind == "OutputMesh" ? ContextKind::OutputMesh : ContextKind::OutputStripQuad);
            // an orientation setting of fixed axis, look at or advanced without an Orient block orients as that block with its defaults
            if (!c.oriented && c.alignment == "fixed_axis") c.orient(so, c.alignment, "zy", c.constant(so, {Base::Float, 3}, {0, 1, 0}), c.fconst(so, 0), oid);
            else if (!c.oriented && c.alignment == "look_at_position") c.orient(so, c.alignment, "zy", c.constant(so, {Base::Float, 3}, {0, 0, 0}), c.fconst(so, 0), oid);
            else if (!c.oriented && c.alignment == "advanced") c.alignment = "axes";
            out.alignment = c.alignment;
            static const std::array<std::string, 12> record = {"position", "color", "alpha", "size", "scale", "angle", "velocity", "texIndex", "pivot", "axisX", "axisY", "axisZ"};
            std::vector<std::uint32_t> args;
            for (const std::string& a : record) args.push_back(c.read_attr(so, a).reg);
            Val visible = c.constant(so, {Base::Bool, 1}, {1});
            args.push_back(visible.reg);
            c.emit(so, O::WriteRecord, {Base::Float, 0}, std::move(args), sys.space == Space::World ? 1u : 0u, 0, oid);
            c.lowering = nullptr;
            sys.outputs.push_back(std::move(out));
            for (const std::string& a : so.loaded) su.loaded.insert(a);
        }
        // pass 3: liveness and layout
        std::set<std::string> stored;
        for (const std::string& a : c.attr_names) {
            const bool written = si_sec.written.count(a) != 0 || su.written.count(a) != 0;
            if (written && su.loaded.count(a) != 0) stored.insert(a);
        }
        sys.immortal = !(mortal && upd != nullptr && upd->setting_flag("reap_particles", true));
        // an authored max_lifetime clamps every lifetime the Initialize writes
        if (mortal && init->setting("max_lifetime_mode", "derived") == "authored" && sys.inputs.size() > 2) {
            const Val cap = c.frame_val(si_sec, Val{sys.inputs[2], {Base::Float, 1}});
            const Val life = c.read_attr(si_sec, "lifetime");
            si_sec.attrs["lifetime"] = c.emit(si_sec, O::Min, {Base::Float, 1}, {life.reg, cap.reg}, 0, 0, info.initialize);
        }
        std::vector<std::string> ordered;
        for (const AttributeInfo& a : standard_attributes()) if (stored.count(std::string(a.name)) != 0) ordered.emplace_back(a.name);
        for (const std::string& a : stored) if (find_standard_attribute(a) == nullptr) ordered.push_back(a);
        std::vector<std::uint32_t> used;
        std::map<std::string, std::uint32_t> slot_of;
        for (const std::string& a : ordered) {
            const RegType t = reg_type(c.attr_port(a));
            const auto [row, lane] = first_fit(used, t.width);
            slot_of[a] = static_cast<std::uint32_t>(sys.layout.attributes.size());
            sys.layout.attributes.push_back(StoredAttribute{a, t, row, lane});
        }
        sys.layout.rows = static_cast<std::uint32_t>(used.size());
        // the stores: every stored attribute leaves the Initialize with its value, the Update stores what it wrote
        for (const std::string& a : ordered) {
            const Val v = c.read_attr(si_sec, a);
            c.emit(si_sec, O::StoreAttribute, {Base::Float, 0}, {v.reg}, slot_of[a], 0, {});
        }
        for (const std::string& a : ordered)
            if (su.written.count(a) != 0) c.emit(su, O::StoreAttribute, {Base::Float, 0}, {su.attrs[a].reg}, slot_of[a], 0, {});
        // loads of attributes that are not stored read their defaults
        auto relink = [&](Section& sec) {
            for (std::size_t i = 0; i < sec.ops.size(); ++i) {
                if (sec.ops[i].code != O::LoadAttribute) continue;
                const std::string name = c.attr_names[sec.ops[i].imm];
                const auto it = slot_of.find(name);
                if (it != slot_of.end()) { sec.ops[i].imm = it->second; continue; }
                std::vector<double> v;
                if (const AttributeInfo* a = find_standard_attribute(name)) v.assign(a->value.begin(), a->value.end());
                v.resize(sec.ops[i].type.width, 0.0);
                const std::uint32_t id = c.constant_id(sec.ops[i].type, std::move(v));
                sec.ops[i].code = O::Const;
                sec.ops[i].imm = id;
                sec.ops[i].args.clear();
            }
        };
        relink(sys.update_ops);
        for (OutputProgram& o : sys.outputs) relink(o.ops);
        compact(sys.initialize_ops);
        compact(sys.update_ops);
        for (OutputProgram& o : sys.outputs) compact(o.ops);
    }
    // spawners: Spawn and Event contexts with their blocks, every input in the frame section
    for (const Context& ctx : flat.contexts) {
        const Node* n = flat.find_node(ctx.node);
        if (n == nullptr || (n->kind != "Spawn" && n->kind != "Event")) continue;
        SpawnProgram sp;
        sp.node = n->id;
        sp.kind = n->kind;
        sp.settings = n->settings;
        sp.inputs = c.frame_inputs(*n);
        for (const std::string& b : ctx.blocks) {
            const Node* bn = flat.find_node(b);
            if (bn == nullptr || find_kind(bn->kind) == nullptr) continue;
            SpawnBlock blk;
            blk.node = bn->id;
            blk.kind = bn->kind;
            blk.attribute = bn->setting("attribute");
            blk.settings = bn->settings;
            blk.inputs = c.frame_inputs(*bn);
            sp.blocks.push_back(std::move(blk));
        }
        for (const FlowEdge& e : flat.flow) {
            if (e.to_node == n->id) (e.to_slot == 1 ? sp.stops : sp.starts).push_back(e.from_node);
            if (e.from_node == n->id) sp.targets.push_back(e.to_node);
        }
        p.spawners.push_back(std::move(sp));
    }
    // the property block: properties first fit, then the frame values
    std::vector<std::uint32_t> used;
    for (PropertySlot& s : p.properties.properties) {
        if (s.width == 0) continue;
        const auto [slot, lane] = first_fit(used, s.width);
        s.slot = slot;
        s.lane = lane;
    }
    for (FrameValue& f : p.properties.frame_values) {
        const auto [slot, lane] = first_fit(used, f.width);
        f.slot = slot;
        f.lane = lane;
    }
    p.properties.slots = static_cast<std::uint32_t>(used.size());
    // the frame section keeps what frame values, spawners, systems and outputs read
    {
        Section& fs = p.frame;
        std::vector<bool> keep(fs.ops.size(), false);
        auto mark = [&](std::uint32_t r) { if (r < keep.size()) keep[r] = true; };
        for (const FrameValue& f : p.properties.frame_values) mark(f.reg);
        for (const SpawnProgram& s : p.spawners) { for (const std::uint32_t r : s.inputs) mark(r); for (const SpawnBlock& b : s.blocks) for (const std::uint32_t r : b.inputs) mark(r); }
        for (const SystemProgram& s : p.systems) {
            for (const std::uint32_t r : s.inputs) mark(r);
            for (const OutputProgram& o : s.outputs) {
                for (const std::uint32_t r : o.inputs) mark(r);
                for (const ShaderValue& v : o.shader_values) mark(v.reg);
            }
            for (const EventOutput& e : s.events) mark(e.count_reg);
        }
        for (std::size_t i = fs.ops.size(); i-- > 0;) if (keep[i]) for (const std::uint32_t a : fs.ops[i].args) mark(a);
        std::vector<std::uint32_t> remap(fs.ops.size(), kNoRegister);
        std::vector<Op> out;
        for (std::size_t i = 0; i < fs.ops.size(); ++i) {
            if (!keep[i]) continue;
            remap[i] = static_cast<std::uint32_t>(out.size());
            Op op = std::move(fs.ops[i]);
            for (std::uint32_t& a : op.args) a = remap[a];
            out.push_back(std::move(op));
        }
        fs.ops = std::move(out);
        auto fix = [&](std::uint32_t& r) { if (r < remap.size()) r = remap[r]; };
        for (FrameValue& f : p.properties.frame_values) fix(f.reg);
        // table indices of curve and gradient inputs are not registers: they keep their values
        for (SpawnProgram& s : p.spawners) {
            for (std::uint32_t& r : s.inputs) fix(r);
            for (SpawnBlock& b : s.blocks) for (std::uint32_t& r : b.inputs) fix(r);
        }
        for (SystemProgram& s : p.systems) {
            for (std::uint32_t& r : s.inputs) fix(r);
            for (OutputProgram& o : s.outputs) {
                for (std::uint32_t& r : o.inputs) fix(r);
                for (ShaderValue& v : o.shader_values) fix(v.reg);
            }
            for (EventOutput& e : s.events) fix(e.count_reg);
        }
    }
    // assets in first use order become sorted names: AssetHandle's imm indexes them
    {
        std::set<std::string> names;
        for (const Op& op : p.frame.ops) if (op.code == O::AssetHandle) names.insert(op.node);
        p.assets.assign(names.begin(), names.end());
        for (const std::string& a : p.assets) {
            const auto t = c.asset_type.find(a);
            p.asset_types.push_back(t != c.asset_type.end() ? t->second : PortType::Texture2D);
        }
        for (Op& op : p.frame.ops)
            if (op.code == O::AssetHandle) {
                op.imm = static_cast<std::uint32_t>(std::lower_bound(p.assets.begin(), p.assets.end(), op.node) - p.assets.begin());
                op.node.clear();
            }
    }
    // pass 4
    (void)bound_program(flat, p);
    for (Issue& i : p.issues) issues.push_back(std::move(i));
    std::sort(issues.begin(), issues.end(), [](const Issue& a, const Issue& b) { return std::tie(a.node, a.kind, a.message) < std::tie(b.node, b.kind, b.message); });
    issues.erase(std::unique(issues.begin(), issues.end(), [](const Issue& a, const Issue& b) { return a.node == b.node && a.kind == b.kind && a.message == b.message; }), issues.end());
    p.issues = std::move(issues);
    return !has_errors(p.issues);
}

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
