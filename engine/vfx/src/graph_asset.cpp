// The VFX graph's assets and exposed properties (manual 49, "The runtime"): bound graphs by id, the resolver, the overrides.
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "jage/assets/assets.hpp"
#include "jage/assets/read_marks.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/sample_assets.hpp"

namespace jage::vfx {
namespace {

struct Bound {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<const BoundGraph>> graphs;
    std::unordered_map<std::uint64_t, std::vector<GraphReference>> references;
    std::unordered_map<std::uint64_t, std::string> failed;  // ids the resolver could not bind, until the next bind
};
Bound& bound() {
    static Bound* b = new Bound;
    return *b;
}
std::atomic<GraphResolver> g_graph_resolver{nullptr};
std::atomic<GraphTextureBinder> g_texture_binder{nullptr};

std::uint64_t hex_id(std::string_view ref) noexcept {
    if (ref.size() != 16) return 0;
    std::uint64_t v = 0;
    for (const char c : ref) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return 0;
        v = v << 4 | static_cast<std::uint64_t>(d);
    }
    return v;
}

std::string folder_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash));
}
std::string join(const std::string& folder, std::string_view ref) { return folder.empty() ? std::string(ref) : folder + "/" + std::string(ref); }

void collect_references(const graph::Graph& g, std::vector<std::string>& out) {
    auto take = [&](const graph::PortValue& v) {
        if (!v.asset.empty() && hex_id(v.asset) == 0 && std::find(out.begin(), out.end(), v.asset) == out.end()) out.push_back(v.asset);
    };
    for (const graph::Node& n : g.nodes) {
        for (const auto& [k, v] : n.inputs) take(v);
        // an output's material, texture, normal map, six-way lightmap and mesh settings
        if (n.kind.starts_with("Output"))
            for (const char* key : {"material", "texture", "normal_map", "positive_lightmap", "negative_lightmap", "mesh"}) {
                graph::PortValue v;
                v.asset = n.setting(key, "");
                take(v);
            }
    }
    for (const graph::Property& p : g.properties) take(p.value);
}

const graph::Property* exposed(const ecs::World& w, ecs::Entity e, std::string_view id_or_name, std::shared_ptr<const BoundGraph>& b, std::string* error) {
    const auto* pg = w.get_read<ParticleGraph>(e);
    if (pg == nullptr) { if (error != nullptr) *error = "the entity has no ParticleGraph"; return nullptr; }
    // strict reads: the graph a rendered and a headless run both find, through the resolver where no renderer bound it
    b = resolve_graph(pg->asset.id, error);
    if (b == nullptr) return nullptr;
    const graph::Property* p = b->graph.find_property(id_or_name);
    if (p == nullptr || !p->exposed) { if (error != nullptr) *error = "the graph has no exposed property " + std::string(id_or_name); return nullptr; }
    return p;
}

ParticleGraphOverride* override_of(ecs::World& w, ecs::Entity e, const graph::Property& p) {
    ParticleGraph& pg = *w.get<ParticleGraph>(e);
    const schema::StringId id = schema::intern(p.id);
    for (ParticleGraphOverride& o : pg.overrides) if (o.property == id) return &o;
    ParticleGraphOverride o;
    o.property = id;
    pg.overrides.push_back(o);
    return &pg.overrides.back();
}

bool wrong(std::string* error, std::string text) {
    if (error != nullptr) *error = std::move(text);
    return false;
}

}  // namespace

namespace {
// The texture inputs of a graph's samplers that read none: given nothing (3D and cube views), a reference that names no asset, and with a
// database a texture of another kind than the sampler's view; each told once a binding, naming its node.
void report_texture_inputs(const BoundGraph& b, std::uint64_t id, assets::Database* db, bool kinds_only = false) {
    struct Want { const char* kind; const char* port; graph::PortType view; };
    static constexpr Want kWants[] = {{"SampleTexture2D", "texture", graph::PortType::Texture2D}, {"AttributeFromMap", "map", graph::PortType::Texture2D},
        {"SampleTexture3D", "texture", graph::PortType::Texture3D}, {"SampleCubemap", "cubemap", graph::PortType::Cubemap}, {"SampleSdf", "sdf", graph::PortType::Texture3D},
        {"PositionSdf", "sdf", graph::PortType::Texture3D}, {"ConformToSdf", "sdf", graph::PortType::Texture3D}, {"CollideSdf", "sdf", graph::PortType::Texture3D},
        {"VectorFieldForce", "field_texture", graph::PortType::Texture3D}};
    const auto view_name = [](graph::PortType t) { return t == graph::PortType::Texture3D ? "a 3D texture" : t == graph::PortType::Cubemap ? "a cube map" : "a 2D texture"; };
    for (const graph::Node& n : b.graph.nodes) {
        const Want* want = nullptr;
        for (const Want& w : kWants) if (n.kind == w.kind) want = &w;
        if (want == nullptr) continue;
        std::string ref, via = "its input";
        if (const graph::Edge* e = b.graph.input_edge(n.id, want->port)) {
            const graph::Node* from = b.graph.find_node(e->from.node);
            const graph::Property* p = from != nullptr && from->kind == "Property" ? b.graph.find_property(from->setting("property")) : nullptr;
            if (p == nullptr) continue;
            ref = p->value.asset;
            via = "property " + p->name + "'s default";
        } else if (const auto it = n.inputs.find(want->port); it != n.inputs.end()) {
            ref = it->second.asset;
        }
        const std::string where = "VFX graph " + assets::AssetId{id}.str() + " node " + n.id + " (" + n.kind + "): ";
        const char* reads = want->view == graph::PortType::Texture2D ? "white" : "zero";
        if (kinds_only && (ref.empty() || graph_reference_id(b, ref) == 0)) continue;
        if (ref.empty()) {
            if (want->view != graph::PortType::Texture2D) core::emit(core::Severity::Warning, "vfx", where + via + " gives no texture: it reads " + reads);
            continue;
        }
        const std::uint64_t asset = graph_reference_id(b, ref);
        if (asset == 0) { core::emit(core::Severity::Warning, "vfx", where + via + " '" + ref + "' names no asset: it reads " + reads); continue; }
        if (db == nullptr) continue;
        const std::shared_ptr<const assets::AssetRecord> rec = db->lookup(assets::AssetId{asset});
        if (rec == nullptr) continue;
        graph::PortType is = graph::PortType::Texture2D;
        if (rec->path.ends_with(".texture")) {
            assets::TextureFile tf;
            std::string why;
            if (!assets::read_texture_file_header(db->checked_file(rec->path), tf, why)) continue;
            is = tf.kind == assets::TextureFile::Kind::Texture3D ? graph::PortType::Texture3D : tf.kind == assets::TextureFile::Kind::Cube ? graph::PortType::Cubemap : graph::PortType::Texture2D;
        }
        if (is != want->view) core::emit(core::Severity::Warning, "vfx", where + rec->path + " is " + view_name(is) + " where it reads " + view_name(want->view) + ": it reads " + reads);
    }
}

void report_texture_kinds(const BoundGraph& b, std::uint64_t id, assets::Database& db) { report_texture_inputs(b, id, &db, true); }
}  // namespace

std::shared_ptr<const BoundGraph> bind_graph(std::uint64_t id, const graph::Graph& g, std::span<const GraphReference> references, const graph::SubgraphResolver* subgraphs) {
    graph::CompileOptions co;
    co.subgraphs = subgraphs;
    const core::ContentHash key = graph::derivation_key(g, co);
    const std::vector<GraphReference> refs(references.begin(), references.end());
    Bound& all = bound();
    {
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.graphs.find(id);
        if (it != all.graphs.end() && it->second->key == key && all.references[id] == refs) return it->second;
    }
    auto b = std::make_shared<BoundGraph>();
    b->graph = g;
    b->key = key;
    b->references = refs;
    b->ok = graph::compile(g, co, b->program);
    if (!b->ok)
        for (const graph::Issue& i : b->program.issues)
            if (i.kind == graph::IssueKind::Error || i.kind == graph::IssueKind::Unsupported) { b->error = (i.node.empty() ? std::string() : i.node + ": ") + i.message; break; }
    for (const std::string& ref : b->program.assets) {
        std::uint64_t a = hex_id(ref);
        if (a == 0) for (const GraphReference& r : refs) if (r.first == ref) a = r.second;
        b->asset_ids.push_back(a);
    }
    b->gpu.resize(b->program.systems.size());
    if (b->ok)
        for (std::uint32_t s = 0; s < b->program.systems.size(); ++s) {
            auto gp = std::make_shared<graph::GpuProgram>();
            if (graph::generate_gpu(g, b->program, s, *gp)) b->gpu[s] = std::move(gp);
        }
    report_texture_inputs(*b, id, nullptr);
    std::shared_ptr<const BoundGraph> made = std::move(b);
    const std::lock_guard<std::mutex> lock(all.mutex);
    all.graphs[id] = made;
    all.references[id] = refs;
    all.failed.erase(id);
    return made;
}

void unbind_graph(std::uint64_t id) {
    Bound& all = bound();
    const std::lock_guard<std::mutex> lock(all.mutex);
    all.graphs.erase(id);
    all.references.erase(id);
    all.failed.erase(id);
}

std::shared_ptr<const BoundGraph> bound_graph(std::uint64_t id) {
    Bound& all = bound();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.graphs.find(id);
    return it == all.graphs.end() ? nullptr : it->second;
}

void set_graph_texture_binder(GraphTextureBinder binder) noexcept { g_texture_binder.store(binder, std::memory_order_release); }
GraphTextureBinder graph_texture_binder() noexcept { return g_texture_binder.load(std::memory_order_acquire); }

std::vector<GraphTextureOverride> document_texture_overrides(const scene::Document& doc) {
    std::vector<GraphTextureOverride> out;
    const auto hex = [](const core::json::Value* v) -> std::uint64_t { return v != nullptr && v->type() == core::json::Type::String ? std::strtoull(v->as_string().c_str(), nullptr, 16) : 0u; };
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        const auto c = e->components.find("ParticleGraph");
        if (c == e->components.end() || c->second.type() != core::json::Type::Object) continue;
        const std::uint64_t graph = hex(c->second.find("asset"));
        const core::json::Value* list = c->second.find("overrides");
        if (graph == 0 || list == nullptr || list->type() != core::json::Type::Array) continue;
        for (const core::json::Value& o : list->as_array()) {
            if (o.type() != core::json::Type::Object) continue;
            const core::json::Value* p = o.find("property");
            if (p == nullptr || p->type() != core::json::Type::String) continue;
            for (const char* key : {"texture", "mesh", "point_cache"})
                if (const std::uint64_t t = hex(o.find(key)); t != 0) out.push_back(GraphTextureOverride{graph, p->as_string(), t});
        }
    }
    return out;
}

std::uint64_t graph_reference_id(const BoundGraph& b, std::string_view reference) noexcept {
    if (reference.empty()) return 0;
    if (const std::uint64_t a = hex_id(reference); a != 0) return a;
    for (const auto& [name, id] : b.references) if (name == reference) return id;
    return 0;
}

namespace {
// the assets of the port types `want` a graph names: literal values, property defaults and the overrides of its effects
std::vector<std::uint64_t> graph_assets_of(const BoundGraph& b, std::uint64_t graph, std::span<const GraphTextureOverride> overrides, bool (*want)(graph::PortType)) {
    std::vector<std::uint64_t> out;
    auto add = [&](std::uint64_t t) { if (t != 0 && std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t); };
    for (std::size_t a = 0; a < b.asset_ids.size() && a < b.program.asset_types.size(); ++a)
        if (want(b.program.asset_types[a])) add(b.asset_ids[a]);
    for (const graph::Property& p : b.graph.properties) {
        if (!want(graph::property_port_type(p.type)) || p.value.asset.empty()) continue;
        if (const std::uint64_t a = hex_id(p.value.asset); a != 0) { add(a); continue; }
        for (const auto& [name, id] : b.references) if (name == p.value.asset) add(id);
    }
    for (const GraphTextureOverride& o : overrides) {
        if (o.graph != graph) continue;
        const graph::Property* p = b.graph.find_property(o.property);
        if (p != nullptr && want(graph::property_port_type(p->type))) add(o.texture);
    }
    return out;
}
bool texture_port(graph::PortType t) { return t == graph::PortType::Texture2D || t == graph::PortType::Texture3D || t == graph::PortType::Cubemap; }
bool sample_port(graph::PortType t) { return t == graph::PortType::Mesh || t == graph::PortType::PointCache; }
}  // namespace

std::vector<std::uint64_t> graph_textures(const BoundGraph& b, std::uint64_t graph, std::span<const GraphTextureOverride> overrides) {
    std::vector<std::uint64_t> out = graph_assets_of(b, graph, overrides, &texture_port);
    // each output's texture, normal map and six-way lightmaps
    for (const graph::Node& n : b.graph.nodes) {
        if (!n.kind.starts_with("Output")) continue;
        for (const char* key : {"texture", "normal_map", "positive_lightmap", "negative_lightmap"})
            if (const std::uint64_t t = graph_reference_id(b, n.setting(key, "")); t != 0 && std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
    }
    return out;
}

std::vector<std::uint64_t> graph_sample_assets(const BoundGraph& b, std::uint64_t graph, std::span<const GraphTextureOverride> overrides) {
    return graph_assets_of(b, graph, overrides, &sample_port);
}

std::vector<std::uint64_t> graph_linear_textures(const BoundGraph& b) {
    std::vector<std::uint64_t> out;
    auto add = [&](std::uint64_t t) { if (t != 0 && std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t); };
    for (const graph::Node& n : b.graph.nodes) {
        if (!n.kind.starts_with("Output")) continue;
        for (const char* key : {"normal_map", "positive_lightmap", "negative_lightmap"}) add(graph_reference_id(b, n.setting(key, "")));
    }
    return out;
}

void set_graph_resolver(GraphResolver resolver) noexcept { g_graph_resolver.store(resolver, std::memory_order_release); }
GraphResolver graph_resolver() noexcept { return g_graph_resolver.load(std::memory_order_acquire); }

std::shared_ptr<const BoundGraph> resolve_graph(std::uint64_t id, std::string* error) {
    if (id == 0) { if (error != nullptr) *error = "no graph asset"; return nullptr; }
    if (auto b = bound_graph(id)) return b;
    Bound& all = bound();
    {
        const std::lock_guard<std::mutex> lock(all.mutex);
        if (const auto it = all.failed.find(id); it != all.failed.end()) { if (error != nullptr) *error = it->second; return nullptr; }
    }
    std::string why;
    if (const GraphResolver r = graph_resolver(); r != nullptr && r(id, why)) return bound_graph(id);
    if (why.empty()) why = "graph asset " + assets::AssetId{id}.str() + " is not bound";
    // a graph the resolver could not bind is not read again for every entity and step, only after the next bind
    if (graph_resolver() != nullptr) { const std::lock_guard<std::mutex> lock(all.mutex); all.failed[id] = why; }
    if (error != nullptr) *error = why;
    return nullptr;
}

namespace {
struct GraphRead { std::string file; assets::ReadMarks marks; std::shared_ptr<const BoundGraph> bound; };
std::mutex g_graph_reads_mutex;
std::map<std::uint64_t, GraphRead> g_graph_reads;
}  // namespace

bool graph_unchanged(assets::Database& db, std::uint64_t id) {
    GraphRead was;
    {
        const std::lock_guard<std::mutex> lock(g_graph_reads_mutex);
        const auto it = g_graph_reads.find(id);
        if (it == g_graph_reads.end()) return false;
        was = it->second;
    }
    const std::shared_ptr<const assets::AssetRecord> rec = db.find(assets::AssetId{id});
    if (rec == nullptr || db.checked_file(rec->path) != was.file || was.bound != bound_graph(id) || !was.marks.hold()) return false;
    const std::string folder = folder_of(rec->path);
    return std::ranges::all_of(was.bound->references, [&](const GraphReference& r) {
        const std::shared_ptr<const assets::AssetRecord> now = db.find_path(join(folder, r.first));
        return (now != nullptr ? now->id.value : 0u) == r.second;
    });
}

bool bind_database_graph(assets::Database& db, std::uint64_t id, std::string& error) {
    assets::ReadMarks marks;
    const std::shared_ptr<const assets::AssetRecord> rec = db.lookup(assets::AssetId{id});
    std::string text, why;
    graph::Graph g;
    if (rec == nullptr || !platform::read_text(db.checked_file(rec->path), text) || !graph::read_graph(text, g, why)) {
        error = "graph asset " + assets::AssetId{id}.str() + (rec != nullptr ? " (" + rec->path + ")" : std::string(" (not in the database)")) + " did not load" + (why.empty() ? std::string() : ": " + why);
        return false;
    }
    const std::string folder = folder_of(rec->path);
    // sub-graphs by id or by a path inside the graph's folder, each read once
    std::map<std::string, std::unique_ptr<graph::Graph>, std::less<>> subs;
    const graph::SubgraphResolver resolver = [&](std::string_view ref) -> const graph::Graph* {
        if (const auto it = subs.find(ref); it != subs.end()) return it->second.get();
        std::unique_ptr<graph::Graph>& slot = subs[std::string(ref)];
        const std::uint64_t sid = hex_id(ref);
        const std::shared_ptr<const assets::AssetRecord> sr = sid != 0 ? db.lookup(assets::AssetId{sid}) : db.find_path(join(folder, ref));
        std::string st, se;
        auto made = std::make_unique<graph::Graph>();
        if (sr == nullptr || !platform::read_text(db.checked_file(sr->path), st) || !graph::read_graph(st, *made, se)) return nullptr;
        marks.add(db.checked_file(sr->path));
        slot = std::move(made);
        return slot.get();
    };
    std::vector<std::string> names;
    collect_references(g, names);
    std::vector<GraphReference> refs;
    for (const std::string& n : names) {
        const std::shared_ptr<const assets::AssetRecord> r = db.find_path(join(folder, n));
        refs.emplace_back(n, r != nullptr ? r->id.value : 0u);
    }
    const std::shared_ptr<const BoundGraph> before = bound_graph(id);
    const std::shared_ptr<const BoundGraph> b = bind_graph(id, g, refs, &resolver);
    if (b != before) report_texture_kinds(*b, id, db);
    // its meshes and point caches for both forms; one that does not load is reported and samples as none
    for (const std::uint64_t a : graph_sample_assets(*b, id)) {
        std::string failed;
        if (!bind_sample_asset(db, a, failed)) core::emit(core::Severity::Warning, "vfx", "VFX graph " + assets::AssetId{id}.str() + ": " + failed);
    }
    if (!b->ok) return true;  // a part of it may come yet
    const std::string file = db.checked_file(rec->path);
    marks.add(file);
    const std::lock_guard<std::mutex> lock(g_graph_reads_mutex);
    g_graph_reads.insert_or_assign(id, GraphRead{file, std::move(marks), b});
    return true;
}

bool set_graph_property(ecs::World& w, ecs::Entity e, std::string_view id_or_name, std::span<const double> value, std::string* error) {
    std::shared_ptr<const BoundGraph> b;
    const graph::Property* p = exposed(w, e, id_or_name, b, error);
    if (p == nullptr) return false;
    const std::uint32_t n = graph::component_count(graph::property_port_type(p->type));
    if (n == 0 || n > 4) return wrong(error, "property " + p->name + " is a " + std::string(graph::property_type_name(p->type)) + ", not a number or vector");
    if (value.size() != n) return wrong(error, "property " + p->name + " takes " + std::to_string(n) + " numbers");
    ParticleGraphOverride& o = *override_of(w, e, *p);
    float* lanes[4] = {&o.value.x, &o.value.y, &o.value.z, &o.value.w};
    for (std::uint32_t c = 0; c < 4; ++c) *lanes[c] = c < n ? static_cast<float>(value[c]) : 0.0f;
    return true;
}

bool set_graph_asset(ecs::World& w, ecs::Entity e, std::string_view id_or_name, std::uint64_t asset, std::string* error) {
    std::shared_ptr<const BoundGraph> b;
    const graph::Property* p = exposed(w, e, id_or_name, b, error);
    if (p == nullptr) return false;
    if (!graph::is_asset(graph::property_port_type(p->type))) return wrong(error, "property " + p->name + " is a " + std::string(graph::property_type_name(p->type)) + ", not an asset");
    ParticleGraphOverride& o = *override_of(w, e, *p);
    if (p->type == graph::PropertyType::Mesh) o.mesh.id = asset;
    else if (p->type == graph::PropertyType::PointCache) o.point_cache.id = asset;
    else o.texture.id = asset;
    return true;
}

bool set_graph_curve(ecs::World& w, ecs::Entity e, std::string_view id_or_name, const ParticleCurve& curve, std::string* error) {
    std::shared_ptr<const BoundGraph> b;
    const graph::Property* p = exposed(w, e, id_or_name, b, error);
    if (p == nullptr) return false;
    if (p->type != graph::PropertyType::Curve) return wrong(error, "property " + p->name + " is not a curve");
    if (!w.has<ParticleGraphCurves>(e) && !w.add(e, ecs::type_id<ParticleGraphCurves>())) return wrong(error, "ParticleGraphCurves does not fit the entity");
    ParticleGraphCurves& c = *w.get<ParticleGraphCurves>(e);
    const schema::StringId id = schema::intern(p->id);
    for (ParticleGraphCurveOverride& o : c.curves) if (o.property == id) { o.curve = curve; return true; }
    c.curves.push_back(ParticleGraphCurveOverride{id, curve});
    return true;
}

bool set_graph_gradient(ecs::World& w, ecs::Entity e, std::string_view id_or_name, const ParticleGradientKeys& gradient, std::string* error) {
    std::shared_ptr<const BoundGraph> b;
    const graph::Property* p = exposed(w, e, id_or_name, b, error);
    if (p == nullptr) return false;
    if (p->type != graph::PropertyType::Gradient) return wrong(error, "property " + p->name + " is not a gradient");
    if (!w.has<ParticleGraphCurves>(e) && !w.add(e, ecs::type_id<ParticleGraphCurves>())) return wrong(error, "ParticleGraphCurves does not fit the entity");
    ParticleGraphCurves& c = *w.get<ParticleGraphCurves>(e);
    const schema::StringId id = schema::intern(p->id);
    for (ParticleGraphGradientOverride& o : c.gradients) if (o.property == id) { o.gradient = gradient; return true; }
    c.gradients.push_back(ParticleGraphGradientOverride{id, gradient});
    return true;
}

bool clear_graph_property(ecs::World& w, ecs::Entity e, std::string_view id_or_name) {
    std::shared_ptr<const BoundGraph> b;
    const graph::Property* p = exposed(w, e, id_or_name, b, nullptr);
    if (p == nullptr) return false;
    ParticleGraph& pg = *w.get<ParticleGraph>(e);
    const schema::StringId id = schema::intern(p->id);
    for (std::size_t i = 0; i < pg.overrides.size(); ++i)
        if (pg.overrides[i].property == id) {
            pg.overrides.erase(pg.overrides.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    if (ParticleGraphCurves* c = w.get<ParticleGraphCurves>(e)) {
        for (std::size_t i = 0; i < c->curves.size(); ++i) if (c->curves[i].property == id) { c->curves.erase(c->curves.begin() + static_cast<std::ptrdiff_t>(i)); return true; }
        for (std::size_t i = 0; i < c->gradients.size(); ++i) if (c->gradients[i].property == id) { c->gradients.erase(c->gradients.begin() + static_cast<std::ptrdiff_t>(i)); return true; }
    }
    return false;
}

bool graph_property(const ecs::World& w, ecs::Entity e, std::string_view id_or_name, std::vector<double>& out) {
    out.clear();
    std::shared_ptr<const BoundGraph> b;
    const graph::Property* p = exposed(w, e, id_or_name, b, nullptr);
    if (p == nullptr) return false;
    const std::uint32_t n = graph::component_count(graph::property_port_type(p->type));
    if (n == 0 || n > 4) return false;
    const schema::StringId id = schema::intern(p->id);
    for (const ParticleGraphOverride& o : w.get_read<ParticleGraph>(e)->overrides)
        if (o.property == id) {
            const float lanes[4] = {o.value.x, o.value.y, o.value.z, o.value.w};
            for (std::uint32_t c = 0; c < n; ++c) out.push_back(static_cast<double>(lanes[c]));
            return true;
        }
    for (std::uint32_t c = 0; c < n; ++c) out.push_back(p->value.numbers.empty() ? 0.0 : p->value.numbers[std::min<std::size_t>(c, p->value.numbers.size() - 1)]);
    return true;
}

bool has_graph_property(const ecs::World& w, ecs::Entity e, std::string_view id_or_name) {
    std::shared_ptr<const BoundGraph> b;
    return exposed(w, e, id_or_name, b, nullptr) != nullptr;
}

std::uint32_t graph_alive(const ecs::World& w, ecs::Entity e, std::uint32_t system) noexcept {
    const auto* st = w.get_read<ParticleGraphState>(e);
    return st != nullptr && system < st->systems.size() ? st->systems[system].alive : 0u;
}

std::uint32_t graph_alive(const ecs::World& w, ecs::Entity e) noexcept {
    const auto* st = w.get_read<ParticleGraphState>(e);
    std::uint32_t n = 0;
    if (st != nullptr) for (const ParticleGraphSystem& s : st->systems) n += s.alive;
    return n;
}

}  // namespace jage::vfx
