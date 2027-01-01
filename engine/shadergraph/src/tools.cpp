// source: own, manual 21 "Editor"

// Shader graph tooling: generated files on disk, compiling them for a profile, folder resolvers, editing operations.
#include "jage/shadergraph/tools.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>

#include "jage/core/saturate.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::shadergraph {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr EntryPoint kEntries[] = {{"vsMain", true}, {"fsMain", false}, {"fsDepthNormals", false, true}, {"vsShadow", true}, {"fsShadow", false, true}};
constexpr EntryPoint kTerrainEntries[] = {{"vsTerrain", true}, {"fsTerrain", false}, {"fsTerrainDepthNormals", false, true}, {"vsTerrainShadow", true}, {"fsTerrainShadow", false, true}};
constexpr EntryPoint kTerrainHolesEntries[] = {{"vsTerrain", true}, {"fsTerrainHoles", false}, {"fsTerrainHolesDepthNormals", false, true}, {"vsTerrainShadow", true}, {"fsTerrainHolesShadow", false, true}};
constexpr EntryPoint kDebugEntries[] = {{"fsMainDebug", false}};
constexpr EntryPoint kCaptureEntries[] = {{"vsImpostorCapture", true}, {"fsImpostorCapture", false}};
constexpr EntryPoint kTerrainDebugEntries[] = {{"fsTerrainDebug", false}};
constexpr EntryPoint kTerrainHolesDebugEntries[] = {{"fsTerrainHolesDebug", false}};

// A guid's file as the caller's index maps it, else the file below `root`; empty with `outside` for a reference that leaves `root`.
std::string resolve(const std::string& root, const std::map<std::string, std::string>& guids, const std::string& reference, bool& outside) {
    outside = false;
    if (reference.rfind("guid:", 0) == 0) {
        const auto it = guids.find(reference.substr(5));
        return it != guids.end() ? it->second : std::string();
    }
    const bool absolute = !reference.empty() && (reference.front() == '/' || reference.front() == '\\' || (reference.size() > 1 && reference[1] == ':'));
    const std::string base = root.empty() ? std::string(".") : root;  // a graph named by its bare file name lies in the working folder
    const std::string path = platform::normalize(platform::join(base, reference));
    if (reference.empty() || absolute || !shaders::inside_shader_roots(path, {base})) { outside = !reference.empty(); return {}; }
    return path;
}
std::string outside_error(const std::string& reference) { return "\"" + reference + "\" is outside the graph's folder (manual 07, \"Shader roots\")"; }
Node* node_of(Graph& g, std::string_view id, std::string& error) {
    Node* n = g.find_node(id);
    if (n == nullptr) error = "no node " + std::string(id);
    return n;
}
const PortDef* port_of(const Graph& g, const Node& n, int port, std::vector<PortDef>& ports) {
    const NodeKind* k = find_node_kind(n.kind);
    if (k == nullptr) return nullptr;
    ports = node_ports(*k, n, g);
    for (const PortDef& p : ports) if (p.id == port) return &p;
    return nullptr;
}
bool reaches(const Graph& g, const std::string& from, const std::string& target) {
    // whether `target` is upstream of `from` (an edge from target's subtree into from would close a cycle)
    std::vector<std::string> stack{from};
    std::vector<std::string> seen;
    while (!stack.empty()) {
        const std::string n = stack.back();
        stack.pop_back();
        if (n == target) return true;
        if (std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
        seen.push_back(n);
        for (const Edge& e : g.edges) if (e.to_node == n) stack.push_back(e.from_node);
    }
    return false;
}
}  // namespace

std::span<const EntryPoint> entry_points(ShaderDomain domain) noexcept {
    if (domain == ShaderDomain::Terrain) return kTerrainEntries;
    if (domain == ShaderDomain::TerrainHoles) return kTerrainHolesEntries;
    return kEntries;
}

std::span<const EntryPoint> debug_entry_points(ShaderDomain domain) noexcept {
    if (domain == ShaderDomain::Terrain) return kTerrainDebugEntries;
    if (domain == ShaderDomain::TerrainHoles) return kTerrainHolesDebugEntries;
    return kDebugEntries;
}

std::span<const EntryPoint> capture_entry_points(ShaderDomain domain) noexcept {
    if (domain == ShaderDomain::Mesh) return kCaptureEntries;
    return {};
}

namespace {
std::string generated_folder() { return platform::join(shaders::cache_directory(), "shadergraph"); }
}  // namespace

bool write_generated(const GeneratedShader& shader, std::string& path, std::string& error) {
    if (!shader.ok) { error = "the graph did not generate"; return false; }
    const std::string dir = generated_folder();
    char name[32];
    std::snprintf(name, sizeof name, "sg_%016llx.slang", static_cast<unsigned long long>(shader.hash));
    path = platform::join(dir, name);
    if (shaders::has_request_index()) return true;
    const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, dir, platform::EngineFolderOnly{});
    if (!platform::create_directories(dir)) { error = "cannot create " + dir; return false; }
    std::string existing;
    if (platform::read_text(path, existing) && existing == shader.source) return true;
    if (!platform::write_text(path, shader.source)) { error = "cannot write " + path; return false; }
    return true;
}

bool compile_generated(const std::string& path, std::string_view target, std::string_view profile, std::string& report, std::string& error, ShaderDomain domain) {
    shaders::Target t = shaders::Target::Metal;
    if (!shaders::parse_target(target, t)) { error = "unknown target " + std::string(target); return false; }
    std::string source_text;
    const bool has_source = !is_terrain_domain(domain) && [&] {
        const platform::EngineRootAccess own_folder(platform::EngineRoot::ShaderCache, generated_folder(), platform::EngineFolderOnly{});
        return platform::read_text(path, source_text);
    }();
    const bool uv23 = has_source && source_text.find("// jage-uv23:") != std::string::npos;
    const bool terrain_sample = has_source && source_text.find("import shadergraph_terrain;") != std::string::npos;
    std::vector<EntryPoint> entries(entry_points(domain).begin(), entry_points(domain).end());
    entries.insert(entries.end(), debug_entry_points(domain).begin(), debug_entry_points(domain).end());
    // the form the entries take where the terrain has a stochastic layer; the low profile and texture slots read no cells
    const bool cells = terrain_sample && !shaders::slots_only(t) && !shaders::profile_rules(profile.empty() ? shaders::default_profile() : profile).low_variant;
    for (const bool sampled : {false, true}) for (const EntryPoint& e : entries) {
        if (sampled && !cells) break;
        shaders::CompileRequest req;
        req.source_path = path;
        req.entry = std::string(e.name);
        req.stage = e.vertex ? shaders::Stage::Vertex : shaders::Stage::Fragment;
        req.target = t;
        req.profile = std::string(profile);
        if (is_terrain_domain(domain)) req.defines.push_back("JAGE_TERRAIN_DOMAIN=1");
        else {
            if (uv23) req.defines.push_back("JAGE_GRAPH_UV23=1");
            if (sampled) req.defines.push_back("JAGE_TERRAIN_SAMPLE_CELLS=1");
        }
        if (e.no_light) req.defines.push_back("JAGE_NO_LIGHT=1");
        req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
        req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
        req.disabled_warnings = generated_disabled_warnings();
        const shaders::CompileResult r = std::move(shaders::compile_batch({&req, 1}).front());  // with its uniformity check
        const std::string name = std::string(e.name) + (sampled ? " with the terrain's cells" : "");
        if (!r.ok) { error = name + ": " + r.diagnostics; return false; }
        char line[256];
        std::snprintf(line, sizeof line, "%s: %zu bytes, %zu bindings, %zu non-uniform resource indices%s\n", name.c_str(), r.code.size(), r.bindings.size(), r.non_uniform.size(), r.diagnostics.empty() ? "" : ", diagnostics");
        report += line;
        if (!r.diagnostics.empty()) report += r.diagnostics + "\n";
    }
    return true;
}

SubGraphResolver folder_subgraph_resolver(std::string root, std::shared_ptr<const std::map<std::string, std::string>> guids, std::shared_ptr<std::set<std::string>> read) {
    if (!guids) guids = std::make_shared<const std::map<std::string, std::string>>();
    return [root = std::move(root), guids = std::move(guids), read = std::move(read)](const std::string& reference, Graph& out, std::string& error) {
        bool outside = false;
        const std::string path = resolve(root, *guids, reference, outside);
        if (path.empty()) { error = outside ? outside_error(reference) : "unknown sub-graph " + reference; return false; }
        if (read != nullptr) read->insert(path);
        return load_graph(path, out, error);
    };
}

IncludeResolver folder_include_resolver(std::string root, std::shared_ptr<const std::map<std::string, std::string>> guids, std::shared_ptr<std::set<std::string>> read) {
    if (!guids) guids = std::make_shared<const std::map<std::string, std::string>>();
    return [root = std::move(root), guids = std::move(guids), read = std::move(read)](const std::string& reference, std::string& text, std::string& error) {
        bool outside = false;
        const std::string path = resolve(root, *guids, reference, outside);
        if (path.empty()) { error = outside ? outside_error(reference) : "cannot read " + reference; return false; }
        if (read != nullptr) read->insert(path);
        // a client holds a record of each shader file, and a file with another ending as it is
        if (const std::string record = path + ".jagefn"; shaders::has_request_index() && platform::exists(record)) return platform::read_utf8_text(record, text, error);
        return platform::read_utf8_text(path, text, error);
    };
}

// ---- editing ------------------------------------------------------------------------------------

bool add_node(Graph& g, std::string_view kind, float x, float y, const Value& settings, std::string& id, std::string& error) {
    const NodeKind* k = find_node_kind(kind);
    if (k == nullptr) { error = "unknown node kind " + std::string(kind); return false; }
    Node n;
    n.id = g.new_node_id();
    n.kind = std::string(kind);
    n.x = x; n.y = y;
    if (settings.type() == Type::Object) n.settings = settings;
    if (n.kind == "Property" && g.find_property(n.setting("property")) == nullptr) { error = "a Property node needs a property"; return false; }
    if (n.kind == "Block") {
        const std::uint32_t bit = block_bit(n.setting("descriptor"));
        if (bit == 0 && !is_custom_block(n)) { error = "unknown block " + n.setting("descriptor"); return false; }
        for (const std::string& b : g.vertex_blocks) if (g.find_node(b)->setting("descriptor") == n.setting("descriptor")) { error = "the stack has " + n.setting("descriptor"); return false; }
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == n.setting("descriptor")) { error = "the stack has " + n.setting("descriptor"); return false; }
        (n.setting("descriptor").rfind("VertexDescription.", 0) == 0 ? g.vertex_blocks : g.fragment_blocks).push_back(n.id);
    }
    id = n.id;
    g.nodes.push_back(std::move(n));
    return true;
}

bool remove_node(Graph& g, std::string_view id, std::string& error) {
    if (g.find_node(id) == nullptr) { error = "no node " + std::string(id); return false; }
    std::erase_if(g.edges, [&](const Edge& e) { return e.from_node == id || e.to_node == id; });
    std::erase_if(g.vertex_blocks, [&](const std::string& b) { return b == id; });
    std::erase_if(g.fragment_blocks, [&](const std::string& b) { return b == id; });
    std::erase_if(g.nodes, [&](const Node& n) { return n.id == id; });
    return true;
}

bool move_nodes(Graph& g, std::span<const std::string> nodes, float dx, float dy, std::string& error) {
    for (const std::string& id : nodes) if (g.find_node(id) == nullptr) { error = "no node " + id; return false; }
    const std::set<std::string_view> chosen(nodes.begin(), nodes.end());
    for (Node& n : g.nodes) if (chosen.contains(n.id)) { n.x += dx; n.y += dy; }
    return true;
}

bool set_group(Graph& g, std::span<const std::string> nodes, std::string_view group, std::string& error) {
    for (const std::string& id : nodes) if (g.find_node(id) == nullptr) { error = "no node " + id; return false; }
    const std::set<std::string_view> chosen(nodes.begin(), nodes.end());
    for (Node& n : g.nodes) if (chosen.contains(n.id)) n.group = group;
    return true;
}

bool copy_nodes(const Graph& g, std::span<const std::string> nodes, Value& fragment, std::string& error) {
    std::set<std::string> chosen;
    for (const std::string& id : nodes) {
        const Node* n = g.find_node(id);
        if (n == nullptr) { error = "no node " + id; return false; }
        if (n->kind != "Block" && n->kind != "SubGraphOutput") chosen.insert(id);
    }
    if (chosen.empty()) { error = "nothing to copy: the master stack has each of its blocks once"; return false; }
    Graph part;
    part.name = g.name;
    std::set<std::string> read;
    for (const Node& n : g.nodes) if (chosen.contains(n.id)) {
        part.nodes.push_back(n);
        read.insert(n.setting("property"));
        read.insert(n.setting("keyword"));
    }
    for (const Edge& e : g.edges) if (chosen.contains(e.from_node) && chosen.contains(e.to_node)) part.edges.push_back(e);
    for (const Property& p : g.properties) if (read.contains(p.id)) part.properties.push_back(p);
    for (const Keyword& k : g.keywords) if (read.contains(k.id)) part.keywords.push_back(k);
    fragment = part.to_json();
    return true;
}

bool paste(Graph& g, const Value& fragment, float dx, float dy, std::vector<std::string>& ids, std::string& error) {
    Graph part;
    if (!part.from_json(fragment, error)) return false;
    if (part.nodes.empty()) { error = "the fragment has no nodes"; return false; }
    std::map<std::string, std::string> names, reads;
    const auto fresh = [](const std::string& wanted, const auto& taken) {
        std::string id = wanted;
        for (int n = 2; taken(id); ++n) id = wanted + "_" + std::to_string(n);
        return id;
    };
    for (Property p : part.properties) {
        const auto it = std::find_if(g.properties.begin(), g.properties.end(), [&](const Property& has) { return has.reference == p.reference; });
        if (it != g.properties.end()) {
            if (it->type != p.type) { error = "the graph has " + p.reference + " with another type"; return false; }
            reads[p.id] = it->id;
            continue;
        }
        const std::string id = fresh(p.id, [&](const std::string& v) { return g.find_property(v) != nullptr; });
        reads[p.id] = id;
        p.id = id;
        g.properties.push_back(std::move(p));
    }
    for (Keyword k : part.keywords) {
        const auto it = std::find_if(g.keywords.begin(), g.keywords.end(), [&](const Keyword& has) { return has.reference == k.reference; });
        if (it != g.keywords.end()) {
            if (it->kind != k.kind) { error = "the graph has the keyword " + k.reference + " with another kind"; return false; }
            reads[k.id] = it->id;
            continue;
        }
        const std::string id = fresh(k.id, [&](const std::string& v) { return g.find_keyword(v) != nullptr; });
        reads[k.id] = id;
        k.id = id;
        g.keywords.push_back(std::move(k));
    }
    for (Node n : part.nodes) {
        if (n.kind == "Block" || n.kind == "SubGraphOutput") { error = "a fragment holds no " + n.kind; return false; }
        const std::string id = g.new_node_id();
        names[n.id] = id;
        n.id = id;
        n.x += dx;
        n.y += dy;
        for (const char* key : {"property", "keyword"})
            if (const auto it = reads.find(n.setting(key)); it != reads.end()) n.settings.set(key, Value(it->second));
        ids.push_back(id);
        g.nodes.push_back(std::move(n));
    }
    for (const Edge& e : part.edges) g.edges.push_back({names[e.from_node], e.from_port, names[e.to_node], e.to_port});
    return true;
}

bool connect(Graph& g, std::string_view from_node, int from_port, std::string_view to_node, int to_port, std::string& error) {
    if (const Node* tn = g.find_node(to_node); tn != nullptr && tn->kind == "BranchOnInputConnection" && to_port == 0) {
        // a connection state input: only a Property node of a custom-binding property
        const Node* fn = g.find_node(from_node);
        const Property* p = fn != nullptr && fn->kind == "Property" ? g.find_property(fn->setting("property")) : nullptr;
        if (p == nullptr || !p->custom_binding) { error = "Branch On Input Connection's Input takes a Property node of a property with custom binding"; return false; }
    }
    Node* from = node_of(g, from_node, error);
    Node* to = node_of(g, to_node, error);
    if (from == nullptr || to == nullptr) return false;
    if (from_node == to_node) { error = "a node cannot feed itself"; return false; }
    std::vector<PortDef> fp, tp;
    const PortDef* out = port_of(g, *from, from_port, fp);
    const PortDef* in = port_of(g, *to, to_port, tp);
    if (out == nullptr || !out->output) { error = "node " + std::string(from_node) + " has no output port " + std::to_string(from_port); return false; }
    if (in == nullptr || in->output) { error = "node " + std::string(to_node) + " has no input port " + std::to_string(to_port); return false; }
    // a Redirect (an elbow) carries whatever reaches it: its output type is its source's
    ValueType out_type = out->type;
    for (const Node* r = from; r != nullptr && r->kind == "Redirect";) {
        const Edge* e = g.input_edge(r->id, 0);
        if (e == nullptr) { out_type = in->type; break; }
        const Node* src = g.find_node(e->from_node);
        std::vector<PortDef> sp;
        const PortDef* so = src != nullptr ? port_of(g, *src, e->from_port, sp) : nullptr;
        if (so == nullptr) break;
        out_type = so->type;
        r = src;
    }
    if (to->kind == "Redirect") out_type = in->type;  // into an elbow: checked where the elbow's output goes
    const bool resource = [](ValueType t) { return t == ValueType::Texture2D || t == ValueType::Texture2DArray || t == ValueType::Texture3D || t == ValueType::Cubemap || t == ValueType::SamplerState || t == ValueType::Gradient; }(in->type);
    const bool out_resource = [](ValueType t) { return t == ValueType::Texture2D || t == ValueType::Texture2DArray || t == ValueType::Texture3D || t == ValueType::Cubemap || t == ValueType::SamplerState || t == ValueType::Gradient; }(out_type);
    if ((resource || out_resource) && in->type != out_type && in->type != ValueType::DynamicVector) { error = "a " + std::string(value_type_name(out_type)) + " output cannot feed a " + std::string(value_type_name(in->type)) + " input"; return false; }
    if (reaches(g, std::string(from_node), std::string(to_node))) { error = "the edge would close a cycle"; return false; }
    std::erase_if(g.edges, [&](const Edge& e) { return e.to_node == to_node && e.to_port == to_port; });
    g.edges.push_back(Edge{std::string(from_node), from_port, std::string(to_node), to_port});
    return true;
}

bool disconnect(Graph& g, std::string_view to_node, int to_port, std::string& error) {
    const std::size_t before = g.edges.size();
    std::erase_if(g.edges, [&](const Edge& e) { return e.to_node == to_node && e.to_port == to_port; });
    if (g.edges.size() == before) { error = "no edge into " + std::string(to_node) + " port " + std::to_string(to_port); return false; }
    return true;
}

bool set_input(Graph& g, std::string_view node, int port, const Value& value, std::string& error) {
    Node* n = node_of(g, node, error);
    if (n == nullptr) return false;
    std::vector<PortDef> ports;
    const PortDef* p = port_of(g, *n, port, ports);
    if (p == nullptr || p->output) { error = "node " + std::string(node) + " has no input port " + std::to_string(port); return false; }
    PortValue v = n->inputs.count(port) ? n->inputs[port] : PortValue{};
    if (!n->inputs.count(port)) { v.value = p->value; v.channel = p->channel; v.space = p->space; v.screen = p->screen; }
    if (value.is_number()) v.value[0] = static_cast<float>(value.as_double());
    else if (value.type() == Type::Bool) v.value[0] = value.as_bool() ? 1.0f : 0.0f;
    else if (value.type() == Type::Array) { for (std::size_t i = 0; i < value.as_array().size() && i < 16; ++i) { if (!value.as_array()[i].is_number()) { error = "numbers expected"; return false; } v.value[i] = static_cast<float>(value.as_array()[i].as_double()); } }
    else if (value.type() == Type::String) v.texture = value.as_string();
    else if (value.type() == Type::Object) {
        if (const Value* c = value.find("channel"); c != nullptr && c->is_number()) v.channel = static_cast<std::uint8_t>(std::min<std::uint8_t>(core::saturate_cast<std::uint8_t>(c->as_double()), 7));
        if (const Value* s = value.find("space"); s != nullptr && s->type() == Type::String && !space_from_name(s->as_string(), v.space)) { error = "unknown space " + s->as_string(); return false; }
        if (const Value* s = value.find("screen"); s != nullptr && s->type() == Type::String && !screen_mode_from_name(s->as_string(), v.screen)) { error = "unknown screen mode " + s->as_string(); return false; }
        if (const Value* t = value.find("texture"); t != nullptr && t->type() == Type::String) v.texture = t->as_string();
        if (const Value* a = value.find("value"); a != nullptr) {
            if (a->is_number()) v.value[0] = static_cast<float>(a->as_double());
            else if (a->type() == Type::Array) for (std::size_t i = 0; i < a->as_array().size() && i < 16; ++i) v.value[i] = static_cast<float>(a->as_array()[i].as_double());
        }
    } else { error = "a number, an array, a texture reference or an object expected"; return false; }
    n->inputs[port] = v;
    return true;
}

bool set_setting(Graph& g, std::string_view node, std::string_view key, const Value& value, std::string& error) {
    Node* n = node_of(g, node, error);
    if (n == nullptr) return false;
    const NodeKind* k = find_node_kind(n->kind);
    if (k == nullptr) { error = "node " + std::string(node) + " has an unknown kind"; return false; }
    const SettingDef* def = nullptr;
    for (const SettingDef& s : k->settings) if (s.name == key) def = &s;
    if (def == nullptr && !(n->kind == "Block" && key == "descriptor")) { error = std::string(k->name) + " has no setting " + std::string(key); return false; }
    if (def != nullptr && def->type == "enum") {
        if (value.type() != Type::String) { error = std::string(key) + ": one of " + std::string(def->choices); return false; }
        const std::string choices(def->choices);
        bool found = false;
        std::size_t s = 0;
        while (s <= choices.size()) { const std::size_t e = choices.find(',', s); const std::string c = choices.substr(s, e == std::string::npos ? std::string::npos : e - s); if (c == value.as_string()) found = true; if (e == std::string::npos) break; s = e + 1; }
        if (!found) { error = std::string(key) + ": one of " + choices; return false; }
    }
    if (def != nullptr && def->type == "bool" && value.type() != Type::Bool) { error = std::string(key) + ": true or false"; return false; }
    if (def != nullptr && def->type == "number" && !value.is_number()) { error = std::string(key) + ": a number"; return false; }
    if (def != nullptr && def->type == "property" && (value.type() != Type::String || g.find_property(value.as_string()) == nullptr)) { error = std::string(key) + ": a property id"; return false; }
    if (n->settings.type() != Type::Object) n->settings = Value(Object{});
    n->settings.set(key, value);
    // ports that vanished lose their edges and values
    const std::vector<PortDef> ports = node_ports(*k, *n, g);
    auto has = [&](int id, bool output) { for (const PortDef& p : ports) if (p.id == id && p.output == output) return true; return false; };
    std::erase_if(g.edges, [&](const Edge& e) { return (e.to_node == node && !has(e.to_port, false)) || (e.from_node == node && !has(e.from_port, true)); });
    std::erase_if(n->inputs, [&](const auto& kv) { return !has(kv.first, false); });
    return true;
}

bool move_node(Graph& g, std::string_view node, float x, float y, std::string& error) {
    Node* n = node_of(g, node, error);
    if (n == nullptr) return false;
    n->x = x; n->y = y;
    return true;
}

bool set_target(Graph& g, std::string_view field, const Value& value, std::string& error) {
    Value t = g.to_json().find("target") != nullptr ? *g.to_json().find("target") : Value(Object{});
    if (t.find(field) == nullptr && field != "depth_normals" && field != "fog" && field != "gi_albedo" && field != "fog_max" && field != "subsurface" && field != "translucency_distance" && field != "shadow_receiver_plane") { error = "the target has no field " + std::string(field); return false; }
    t.set(field, value);
    Value doc = g.to_json();
    doc.set("target", t);
    Graph changed;
    if (!changed.from_json(doc, error)) return false;
    g.target = changed.target;
    return true;
}

bool add_property(Graph& g, std::string_view type, std::string_view name, std::string_view reference, std::string& id, std::string& error) {
    PropertyType t;
    if (!property_type_from_name(type, t)) { error = "unknown property type " + std::string(type); return false; }
    if (reference.empty() || reference[0] != '_') { error = "a reference starts with an underscore (_BaseColor)"; return false; }
    if (g.find_property(reference) != nullptr) { error = "the graph has a property " + std::string(reference); return false; }
    Property p;
    p.id = "p" + std::to_string(g.next_id++);
    p.name = std::string(name.empty() ? reference.substr(1) : name);
    p.reference = std::string(reference);
    p.type = t;
    if (t == PropertyType::Color) p.value = {1, 1, 1, 1};
    id = p.id;
    g.properties.push_back(std::move(p));
    return true;
}

bool remove_property(Graph& g, std::string_view key, std::string& error) {
    const Property* p = g.find_property(key);
    if (p == nullptr) { error = "no property " + std::string(key); return false; }
    const std::string id = p->id;
    for (const Node& n : g.nodes) if (n.kind == "Property" && n.setting("property") == id) { error = "node " + n.id + " reads the property: remove it first"; return false; }
    std::erase_if(g.properties, [&](const Property& q) { return q.id == id; });
    return true;
}

bool set_property(Graph& g, std::string_view key, std::string_view field, const Value& value, std::string& error) {
    Property* p = g.find_property(key);
    if (p == nullptr) { error = "no property " + std::string(key); return false; }
    Value doc = g.to_json();
    Array& props = doc.find("properties")->as_array();
    for (Value& pv : props) {
        if (pv.find("id")->as_string() != p->id) continue;
        if (field == "id") { error = "the id does not change"; return false; }
        pv.set(field, value);
    }
    Graph changed;
    if (!changed.from_json(doc, error)) return false;
    *p = *changed.find_property(p->id);
    return true;
}

bool add_keyword(Graph& g, std::string_view kind, std::string_view name, std::string_view reference, std::string& id, std::string& error) {
    if (kind != "boolean" && kind != "enum") { error = "a keyword is boolean or enum"; return false; }
    if (reference == "gi_albedo") { error = "keyword reference 'gi_albedo' is reserved"; return false; }
    if (reference == "fog_max") { error = "keyword reference 'fog_max' is reserved"; return false; }
    if (reference.empty() || g.find_keyword(reference) != nullptr || g.find_property(reference) != nullptr) { error = "the reference is empty or taken: " + std::string(reference); return false; }
    Keyword k;
    k.id = "k" + std::to_string(g.next_id++);
    k.name = std::string(name.empty() ? reference : name);
    k.reference = std::string(reference);
    k.kind = kind == "enum" ? KeywordKind::Enum : KeywordKind::Boolean;
    if (k.kind == KeywordKind::Enum) k.entries = {KeywordEntry{1, "A", "A"}, KeywordEntry{2, "B", "B"}};
    id = k.id;
    g.keywords.push_back(std::move(k));
    return true;
}

bool add_block(Graph& g, std::string_view descriptor, std::string& id, std::string& error) {
    Object s;
    // "VertexDescription.<name>#<width>": a custom interpolator block
    const std::size_t hash = descriptor.find('#');
    s.emplace_back("descriptor", Value(std::string(descriptor.substr(0, hash))));
    if (hash != std::string_view::npos) {
        if (descriptor.rfind("VertexDescription.", 0) != 0) { error = "custom interpolators are vertex blocks (VertexDescription.<name>#<width>)"; return false; }
        s.emplace_back("custom_width", Value(std::clamp(std::atoi(std::string(descriptor.substr(hash + 1)).c_str()), 1, 4)));
    }
    return add_node(g, "Block", 0, 0, Value(std::move(s)), id, error);
}

Graph new_graph(std::string_view name, TargetMaterial material) {
    Graph g;
    g.name = std::string(name);
    g.path = "Shader Graphs";
    g.target.material = material;
    std::string id, error;
    for (const char* d : {"VertexDescription.Position", "VertexDescription.Normal", "VertexDescription.Tangent", "SurfaceDescription.BaseColor"}) (void)add_block(g, d, id, error);
    if (material == TargetMaterial::Lit)
        for (const char* d : {"SurfaceDescription.NormalTS", "SurfaceDescription.Metallic", "SurfaceDescription.Smoothness", "SurfaceDescription.Emission", "SurfaceDescription.Occlusion"}) (void)add_block(g, d, id, error);
    float y = 0;
    for (const std::string& b : g.vertex_blocks) { g.find_node(b)->y = y; y += 60; }
    y += 120;
    for (const std::string& b : g.fragment_blocks) { g.find_node(b)->y = y; y += 60; }
    return g;
}

Value describe(const Graph& g, const GenerateOptions& options) {
    Object o;
    o.emplace_back("graph", g.to_json());
    Array nodes;
    Graph canonical = g;
    canonical.canonicalise();
    for (const Node& n : canonical.nodes) {
        Object no;
        no.emplace_back("id", Value(n.id));
        no.emplace_back("kind", Value(n.kind));
        const NodeKind* k = find_node_kind(n.kind);
        no.emplace_back("title", Value(k != nullptr ? std::string(k->title) : n.kind));
        no.emplace_back("supported", Value(k != nullptr));
        no.emplace_back("x", float_value(n.x));
        no.emplace_back("y", float_value(n.y));
        if (!n.group.empty()) no.emplace_back("group", Value(n.group));
        no.emplace_back("settings", n.settings);
        Array ports;
        if (k != nullptr)
            for (const PortDef& p : node_ports(*k, n, g)) {
                Object po;
                po.emplace_back("id", Value(p.id));
                po.emplace_back("name", Value(p.name));
                po.emplace_back("type", Value(value_type_name(p.type)));
                po.emplace_back("output", Value(p.output));
                po.emplace_back("connected", Value(p.output ? std::any_of(g.edges.begin(), g.edges.end(), [&](const Edge& e) { return e.from_node == n.id && e.from_port == p.id; }) : g.input_edge(n.id, p.id) != nullptr));
                if (!p.output) {
                    // the unconnected value: the node's, else the port's default (its channels)
                    const auto in = n.inputs.find(p.id);
                    const std::array<float, 16>& v = in != n.inputs.end() ? in->second.value : p.value;
                    const std::uint32_t count = p.type == ValueType::Matrix2 ? 4u : p.type == ValueType::Matrix3 ? 9u : p.type == ValueType::Matrix4 ? 16u : std::min(4u, std::max(1u, channel_count(p.type)));
                    Array values;
                    for (std::uint32_t i = 0; i < count; ++i) values.push_back(float_value(v[i]));
                    po.emplace_back("value", Value(std::move(values)));
                }
                ports.emplace_back(std::move(po));
            }
        no.emplace_back("ports", Value(std::move(ports)));
        nodes.emplace_back(std::move(no));
    }
    o.emplace_back("nodes", Value(std::move(nodes)));
    Array edges;
    for (const Edge& e : canonical.edges) {
        Object eo;
        eo.emplace_back("from_node", Value(e.from_node));
        eo.emplace_back("from_port", Value(e.from_port));
        eo.emplace_back("to_node", Value(e.to_node));
        eo.emplace_back("to_port", Value(e.to_port));
        edges.emplace_back(std::move(eo));
    }
    o.emplace_back("edges", Value(std::move(edges)));
    const GeneratedShader gen = g.kind == GraphKind::Shader ? generate(g, options) : GeneratedShader{};
    Object go;
    go.emplace_back("ok", Value(gen.ok));
    Array errors, issues, unsupported, props;
    for (const std::string& e : gen.errors) errors.emplace_back(e);
    for (const std::string& e : gen.issues) issues.emplace_back(e);
    for (const std::string& e : gen.unsupported) unsupported.emplace_back(e);
    for (const PropertySlot& s : gen.properties) {
        Object so;
        so.emplace_back("reference", Value(s.reference));
        so.emplace_back("type", Value(property_type_name(s.type)));
        so.emplace_back("offset", Value(static_cast<int>(s.offset)));
        so.emplace_back("slots", Value(static_cast<int>(s.slots)));
        so.emplace_back("implicit", Value(s.implicit));
        props.emplace_back(std::move(so));
    }
    go.emplace_back("errors", Value(std::move(errors)));
    go.emplace_back("issues", Value(std::move(issues)));
    go.emplace_back("unsupported", Value(std::move(unsupported)));
    go.emplace_back("properties", Value(std::move(props)));
    go.emplace_back("block_slots", Value(static_cast<int>(gen.block_slots)));
    char hash[32];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(gen.hash));
    go.emplace_back("hash", Value(std::string(hash)));
    if (gen.ok && (options.domain == ShaderDomain::Mesh || options.domain == ShaderDomain::Vegetation)) {
        go.emplace_back("shadow_rests", Value(gen.shadow_frame.empty()));
        if (!gen.shadow_frame.empty()) go.emplace_back("shadow_frame", Value(gen.shadow_frame));
    }
    o.emplace_back("generation", Value(std::move(go)));
    return Value(std::move(o));
}

Value library_json() {
    Array kinds;
    for (const NodeKind& k : node_kinds()) {
        Object ko;
        ko.emplace_back("kind", Value(std::string(k.name)));
        ko.emplace_back("title", Value(std::string(k.title)));
        ko.emplace_back("category", Value(std::string(k.category)));
        ko.emplace_back("doc", Value(std::string(k.doc)));
        Array ports;
        Node probe;
        probe.kind = std::string(k.name);
        for (const PortDef& p : node_ports(k, probe, Graph{})) {
            Object po;
            po.emplace_back("id", Value(p.id));
            po.emplace_back("name", Value(p.name));
            po.emplace_back("type", Value(value_type_name(p.type)));
            po.emplace_back("output", Value(p.output));
            ports.emplace_back(std::move(po));
        }
        ko.emplace_back("ports", Value(std::move(ports)));
        Array settings;
        for (const SettingDef& s : k.settings) {
            Object so;
            so.emplace_back("name", Value(std::string(s.name)));
            so.emplace_back("type", Value(std::string(s.type)));
            so.emplace_back("doc", Value(std::string(s.doc)));
            if (!s.choices.empty()) so.emplace_back("choices", Value(std::string(s.choices)));
            settings.emplace_back(std::move(so));
        }
        ko.emplace_back("settings", Value(std::move(settings)));
        kinds.emplace_back(std::move(ko));
    }
    return Value(std::move(kinds));
}

}  // namespace jage::shadergraph
