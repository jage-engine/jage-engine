// Particle assets (manual 31, "Particle assets"): vfx/<name>.particles.json, emitters as schema JSON of their components.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <unordered_map>

#include "jage/assets/assets.hpp"
#include "jage/assets/read_marks.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/sample_assets.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::vfx {
namespace {
using core::json::Value;

// the components an asset carries, in this order
constexpr const char* kComponents[] = {"ParticleEmitter", "ParticleShape", "ParticleVelocity", "ParticleLimitVelocity", "ParticleInheritVelocity", "ParticleForce",
                                       "ParticleColorOverLifetime", "ParticleColorBySpeed", "ParticleSizeOverLifetime", "ParticleSizeBySpeed", "ParticleRotationOverLifetime",
                                       "ParticleRotationBySpeed", "ParticleNoise", "ParticleCollision", "ParticleCollisionDecal", "ParticleSubEmitters", "ParticleTextureSheet", "ParticleTrails",
                                       "ParticleRenderer", "ParticleLod", "TrailRenderer"};

// entity references inside an asset are node indices ("node:3"); the codec's context is the thread's current mapping
constinit thread_local const std::vector<ecs::Entity>* t_nodes = nullptr;
constinit thread_local const std::unordered_map<std::uint64_t, std::size_t>* t_index = nullptr;

std::string entity_to_node(std::uint64_t id) {
    if (t_index == nullptr || id == 0) return {};
    const auto it = t_index->find(id);
    return it == t_index->end() ? std::string() : "node:" + std::to_string(it->second);
}
bool node_to_entity(std::string_view text, std::uint64_t& id) {
    id = 0;
    if (text.empty() || text == "0") return true;
    if (!text.starts_with("node:") || t_nodes == nullptr) return false;
    const std::size_t k = static_cast<std::size_t>(std::strtoull(std::string(text.substr(5)).c_str(), nullptr, 10));
    if (k >= t_nodes->size()) return false;
    id = (*t_nodes)[k].id();
    return true;
}
// asset references as the scene documents hold them: 16 hex digits
std::string asset_to_hex(std::uint64_t id, std::uint64_t) {
    if (id == 0) return {};
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    return hex;
}
bool hex_to_asset(std::string_view text, std::uint64_t, std::uint64_t& id) { id = text.empty() ? 0 : std::strtoull(std::string(text).c_str(), nullptr, 16); return true; }
schema::RefCodec node_codec() {
    schema::RefCodec c = schema::default_ref_codec();
    c.entity_to_text = &entity_to_node;
    c.entity_from_text = &node_to_entity;
    c.asset_to_text = &asset_to_hex;
    c.asset_from_text = &hex_to_asset;
    return c;
}

std::mutex g_assets_mutex;
std::atomic<std::uint64_t> g_asset_generation{0};
std::unordered_map<std::uint64_t, std::shared_ptr<const ParticleAsset>> g_assets;

std::mutex g_expected_mutex;
std::atomic<std::size_t> g_expected_count{0};
struct ExpectToken;
std::unordered_map<std::uint64_t, std::vector<const ExpectToken*>> g_expected;  // by asset id, the tokens that name it

struct ExpectToken {
    std::vector<std::uint64_t> ids;
    std::shared_ptr<const renderer::DocumentAsker> asker;
    ExpectToken(std::span<const std::uint64_t> named, std::shared_ptr<const renderer::DocumentAsker> by) : ids(named.begin(), named.end()), asker(std::move(by)) {
        const std::lock_guard<std::mutex> lock(g_expected_mutex);
        for (const std::uint64_t id : ids) g_expected[id].push_back(this);
        g_expected_count.store(g_expected.size(), std::memory_order_release);
    }
    ~ExpectToken() {
        const std::lock_guard<std::mutex> lock(g_expected_mutex);
        for (const std::uint64_t id : ids)
            if (const auto it = g_expected.find(id); it != g_expected.end() && std::erase(it->second, this) != 0 && it->second.empty()) g_expected.erase(it);
        g_expected_count.store(g_expected.size(), std::memory_order_release);
    }
    [[nodiscard]] bool holds() const noexcept { return asker == nullptr || !asker->rests.load(std::memory_order_acquire); }
    ExpectToken(const ExpectToken&) = delete;
    ExpectToken& operator=(const ExpectToken&) = delete;
};

}  // namespace

std::shared_ptr<const void> expect_assets(std::span<const std::uint64_t> ids, std::shared_ptr<const renderer::DocumentAsker> asker) {
    return ids.empty() ? nullptr : std::shared_ptr<const void>(std::make_shared<const ExpectToken>(ids, std::move(asker)));
}

bool asset_expected(std::uint64_t id) noexcept {
    if (g_expected_count.load(std::memory_order_acquire) == 0) return false;
    const std::lock_guard<std::mutex> lock(g_expected_mutex);
    const auto it = g_expected.find(id);
    return it != g_expected.end() && std::any_of(it->second.begin(), it->second.end(), [](const ExpectToken* t) { return t->holds(); });
}

bool effects_wait(ecs::World& world) {
    if (g_expected_count.load(std::memory_order_acquire) == 0) return false;
    ecs::Query effects(world, ecs::QueryDesc{{ecs::type_id<ParticleEffect>()}, {}, {}, {}, false}), graphs(world, ecs::QueryDesc{{ecs::type_id<ParticleGraph>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : effects.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) if (const ParticleEffect& fx = v.get_read<ParticleEffect>()[r]; v.enabled(r) && !fx.spawned && asset_expected(fx.asset.id)) return true;
    for (ecs::ChunkView& v : graphs.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const auto* stop = v.enabled(r) ? world.get_read<ParticleStop>(v.entities()[r]) : nullptr;
            if (v.enabled(r) && (stop == nullptr || !stop->awake) && asset_expected(v.get_read<ParticleGraph>()[r].asset.id)) return true;
        }
    return false;
}

Value asset_to_json(const ParticleAsset& a) {
    core::json::Object o;
    o.emplace_back("format", Value("jage-particles"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(a.name));
    core::json::Array nodes;
    for (const ParticleAsset::Node& n : a.nodes) {
        core::json::Object no;
        no.emplace_back("name", Value(n.name));
        no.emplace_back("parent", Value(static_cast<std::int64_t>(n.parent)));
        if (!n.transform.is_null()) no.emplace_back("transform", n.transform);
        no.emplace_back("components", n.components.is_null() ? Value(core::json::Object{}) : n.components);
        nodes.emplace_back(std::move(no));
    }
    o.emplace_back("nodes", Value(std::move(nodes)));
    return Value(std::move(o));
}

bool asset_from_json(const Value& v, ParticleAsset& out, std::vector<std::string>& issues) {
    out = ParticleAsset{};
    const Value* format = v.find("format");
    if (format == nullptr || format->type() != core::json::Type::String || format->as_string() != "jage-particles") { issues.push_back("not a jage-particles file"); return false; }
    if (std::string newer; core::newer_format(v, "jage-particles", newer)) { issues.push_back(std::move(newer)); return false; }
    if (const Value* n = v.find("name"); n != nullptr && n->type() == core::json::Type::String) out.name = n->as_string();
    const Value* nodes = v.find("nodes");
    if (nodes == nullptr || nodes->type() != core::json::Type::Array || nodes->as_array().empty()) { issues.push_back("nodes: a non-empty array"); return false; }
    for (std::size_t i = 0; i < nodes->as_array().size(); ++i) {
        const Value& nv = nodes->as_array()[i];
        ParticleAsset::Node node;
        if (const Value* n = nv.find("name"); n != nullptr && n->type() == core::json::Type::String) node.name = n->as_string();
        if (const Value* p = nv.find("parent"); p != nullptr && p->is_number()) node.parent = static_cast<std::int32_t>(p->as_int());
        if (node.parent >= static_cast<std::int32_t>(i) || (i == 0 && node.parent != -1) || (i > 0 && node.parent < 0)) { issues.push_back("nodes[" + std::to_string(i) + "].parent: an earlier node (the first is the root)"); return false; }
        if (const Value* t = nv.find("transform")) node.transform = *t;
        if (const Value* c = nv.find("components")) {
            if (c->type() != core::json::Type::Object) { issues.push_back("nodes[" + std::to_string(i) + "].components: an object"); return false; }
            for (const auto& [k, cv] : c->as_object()) {
                const bool known = std::find_if(std::begin(kComponents), std::end(kComponents), [&](const char* n) { return k == n; }) != std::end(kComponents);
                if (!known) issues.push_back("nodes[" + std::to_string(i) + "]: " + k + " is not a VFX component, left out");
            }
            node.components = *c;
        }
        out.nodes.push_back(std::move(node));
    }
    return true;
}

ParticleAsset capture_asset(const ecs::World& world, ecs::Entity root, std::string_view name) {
    ParticleAsset a;
    a.name = std::string(name);
    std::vector<ecs::Entity> nodes{root};
    std::vector<std::int32_t> parents{-1};
    for (std::size_t i = 0; i < nodes.size(); ++i)
        for (const schema::EntityRef c : ecs::children_of(world, nodes[i])) { nodes.push_back(ecs::Entity::from_id(c.id)); parents.push_back(static_cast<std::int32_t>(i)); }
    std::unordered_map<std::uint64_t, std::size_t> index;
    for (std::size_t i = 0; i < nodes.size(); ++i) index[nodes[i].id()] = i;
    t_index = &index;
    const schema::RefCodec codec = node_codec();
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        ParticleAsset::Node n;
        n.parent = parents[i];
        if (const auto* en = world.get_read<scene::EntityName>(nodes[i])) n.name = std::string(schema::intern_text(en->name));
        if (n.name.empty()) n.name = i == 0 ? std::string(name) : "emitter " + std::to_string(i);
        if (i > 0) if (const auto* t = world.get_read<scene::Transform>(nodes[i])) n.transform = schema::to_json(*schema::find_type("Transform"), t, codec);
        core::json::Object comps;
        for (const char* cn : kComponents) {
            const schema::Type* t = schema::find_type(cn);
            if (t == nullptr) continue;
            const void* data = world.get_read(nodes[i], t->hash);
            if (data != nullptr) comps.emplace_back(cn, schema::to_json(*t, data, codec));
        }
        n.components = Value(std::move(comps));
        a.nodes.push_back(std::move(n));
    }
    t_index = nullptr;
    return a;
}

ecs::Entity instantiate_asset(ecs::World& world, const ParticleAsset& asset, ecs::Entity parent, std::vector<std::string>& issues, std::vector<ecs::Entity>* spawned_nodes) {
    link_vfx_components();
    std::vector<ecs::Entity> made;
    for (std::size_t i = 0; i < asset.nodes.size(); ++i) {
        const ecs::Entity e = world.create<scene::Transform>();
        made.push_back(e);
        const ParticleAsset::Node& n = asset.nodes[i];
        const ecs::Entity up = n.parent < 0 ? parent : made[static_cast<std::size_t>(n.parent)];
        if (world.alive(up)) (void)ecs::set_parent(world, e, up);
        if (!n.name.empty()) world.set(e, scene::EntityName{schema::intern(n.name)});
    }
    t_nodes = &made;
    const schema::RefCodec codec = node_codec();
    for (std::size_t i = 0; i < asset.nodes.size(); ++i) {
        const ParticleAsset::Node& n = asset.nodes[i];
        std::vector<schema::Issue> si;
        if (n.transform.type() == core::json::Type::Object) (void)schema::from_json(*schema::find_type("Transform"), n.transform, world.get<scene::Transform>(made[i]), si, codec);
        if (n.components.type() == core::json::Type::Object)
            for (const auto& [k, cv] : n.components.as_object()) {
                const schema::Type* t = schema::find_type(k);
                const bool known = std::find_if(std::begin(kComponents), std::end(kComponents), [&](const char* x) { return k == x; }) != std::end(kComponents);
                if (t == nullptr || !known) continue;
                if (!world.add(made[i], t->hash)) { issues.push_back(asset.name + ": " + k + " does not fit the entity"); continue; }
                (void)schema::from_json(*t, cv, world.get(made[i], t->hash), si, codec);
            }
        for (const schema::Issue& s : si) issues.push_back(asset.name + "/" + n.name + ": " + s.type + (s.field.empty() ? "" : "." + s.field) + ": " + s.message);
    }
    t_nodes = nullptr;
    if (spawned_nodes != nullptr) *spawned_nodes = made;
    return made.empty() ? ecs::kNullEntity : made[0];
}

void bind_asset(std::uint64_t id, ParticleAsset asset) {
    const std::string text = core::json::write(asset_to_json(asset));
    std::shared_ptr<const ParticleAsset> held = bound_asset(id);
    // the same content bound again keeps the asset its readers hold
    if (held != nullptr && core::json::write(asset_to_json(*held)) == text) return;
    auto made = std::make_shared<const ParticleAsset>(std::move(asset));
    {
        const std::lock_guard<std::mutex> lock(g_assets_mutex);
        g_assets[id] = std::move(made);
    }
    g_asset_generation.fetch_add(1, std::memory_order_release);
}

std::uint64_t asset_bind_generation() noexcept { return g_asset_generation.load(std::memory_order_acquire); }

std::shared_ptr<const ParticleAsset> bound_asset(std::uint64_t id) {
    const std::lock_guard<std::mutex> lock(g_assets_mutex);
    const auto it = g_assets.find(id);
    return it == g_assets.end() ? nullptr : it->second;
}

namespace {
std::atomic<AssetResolver> g_resolver{nullptr};
}  // namespace

void set_asset_resolver(AssetResolver resolver) noexcept { g_resolver.store(resolver, std::memory_order_release); }
AssetResolver asset_resolver() noexcept { return g_resolver.load(std::memory_order_acquire); }

namespace {
// A particle asset as it was bound, and its file then.
struct AssetRead { std::string file; assets::ReadMarks marks; std::shared_ptr<const ParticleAsset> bound; };
std::mutex g_reads_mutex;
std::unordered_map<std::uint64_t, AssetRead> g_reads;

// The bound asset, while its file is the one it was read from.
std::shared_ptr<const ParticleAsset> unchanged_asset(std::uint64_t id, std::string_view file) {
    AssetRead was;
    {
        const std::lock_guard<std::mutex> lock(g_reads_mutex);
        const auto it = g_reads.find(id);
        if (it == g_reads.end() || it->second.file != file) return nullptr;
        was = it->second;
    }
    return was.bound == bound_asset(id) && was.marks.hold() ? was.bound : nullptr;
}

void note_read(std::uint64_t id, const std::string& file, assets::ReadMarks marks) {
    marks.add(file);
    const std::lock_guard<std::mutex> lock(g_reads_mutex);
    g_reads.insert_or_assign(id, AssetRead{file, std::move(marks), bound_asset(id)});
}
}  // namespace

bool bind_database_asset(assets::Database& db, std::uint64_t id, std::string& error) {
    const std::shared_ptr<const assets::AssetRecord> rec = db.lookup(assets::AssetId{id});
    if (rec != nullptr) return bind_asset_file(id, db.checked_file(rec->path), rec->path, error);
    error = "particle asset " + assets::AssetId{id}.str() + " (not in the database) did not load";
    return false;
}

bool bind_asset_file(std::uint64_t id, const std::string& file, std::string_view path, std::string& error) {
    assets::ReadMarks marks;
    std::string text;
    Value v;
    core::json::ParseError perr;
    ParticleAsset asset;
    std::vector<std::string> issues;
    if (!platform::read_text(file, text) || !core::json::parse(text, v, perr) || !asset_from_json(v, asset, issues)) {
        error = "particle asset " + assets::AssetId{id}.str() + " (" + std::string(path) + ") did not load" + (issues.empty() ? std::string() : ": " + issues.front());
        return false;
    }
    bind_asset(id, std::move(asset));
    note_read(id, file, std::move(marks));
    return true;
}

namespace {
constexpr std::uint64_t kParticlesTag = core::fnv1a64(ParticleAssetTag::name);
constexpr std::uint64_t kGraphTag = core::fnv1a64(VfxGraphAssetTag::name);

// a particle asset reference and where it was found, for the missing-asset report
struct ParticleRef { std::uint64_t id = 0; std::string document, entity, component, field; };

// every AssetRef field of the "particles" (or `tag`) type the components name, scalar or fixed array
void particle_refs(std::string_view document, std::string_view entity, const std::map<std::string, Value>& components, std::vector<ParticleRef>& out, std::uint64_t tag = kParticlesTag) {
    const schema::ReadScope read("vfx");
    for (const auto& [type_name, value] : components) {
        const std::string& component = type_name;
        const schema::Type* t = schema::find_type(component);
        if (t == nullptr || value.type() != core::json::Type::Object) continue;
        for (const schema::Field& f : t->fields) {
            if (f.kind != schema::Kind::AssetRef || f.type != tag) continue;
            const Value* v = value.find(f.name);
            if (v == nullptr) continue;
            auto take = [&](const Value& x) {
                if (x.type() != core::json::Type::String || x.as_string().empty()) return;
                const std::uint64_t id = std::strtoull(x.as_string().c_str(), nullptr, 16);
                if (id == 0 || std::any_of(out.begin(), out.end(), [id](const ParticleRef& r) { return r.id == id; })) return;
                out.push_back(ParticleRef{id, std::string(document), std::string(entity), component, std::string(f.name)});
            };
            if (v->type() == core::json::Type::Array) for (const Value& x : v->as_array()) take(x);
            else take(*v);
        }
    }
}

void document_refs(const scene::Document& doc, std::vector<ParticleRef>& refs, std::vector<ParticleRef>& graphs) {
    const std::string label = !doc.name().empty() ? std::string(doc.name()) : std::string(doc.directory());
    for (const scene::LocalId id : doc.all())
        if (const scene::Entity* e = doc.find(id)) {
            particle_refs(label, !e->name.empty() ? e->name : e->id.str(), e->components, refs);
            particle_refs(label, !e->name.empty() ? e->name : e->id.str(), e->components, graphs, kGraphTag);
        }
}

// `kept`, for a document read beside the frame: the word on what it finds before it is bound, and the bound samples themselves.
bool bind_named_assets(assets::Database& db, const scene::Document& doc, std::vector<renderer::SinkDocument>& emitters, const std::shared_ptr<const renderer::DocumentAsker>& asker,
                       std::vector<std::shared_ptr<const void>>* kept, std::string& error) {
    std::vector<ParticleRef> refs, graphs;
    document_refs(doc, refs, graphs);
    bool ok = true;
    // VFX graphs (manual 49, "Bound graphs"): each graph once, its textures and its effects' texture overrides owned by the graph
    const std::vector<GraphTextureOverride> overrides = graphs.empty() ? std::vector<GraphTextureOverride>{} : document_texture_overrides(doc);
    for (const ParticleRef& ref : graphs) {
        std::string why;
        if ((kept == nullptr || !graph_unchanged(db, ref.id)) && !bind_database_graph(db, ref.id, why)) { error += why + "; "; ok = false; continue; }
        const std::shared_ptr<const BoundGraph> b = bound_graph(ref.id);
        if (b == nullptr) continue;
        // the meshes and point caches this document's effects set
        for (const std::uint64_t a : graph_sample_assets(*b, ref.id, overrides))
            if (!bind_sample_asset(db, a, why)) { error += why + "; "; ok = false; }
            else if (kept != nullptr) kept->push_back(shape_mesh(a));
        std::vector<std::uint64_t> textures = graph_textures(*b, ref.id, overrides);
        std::vector<std::uint64_t> linear = graph_linear_textures(*b);
        std::erase_if(textures, [&](std::uint64_t id) { return std::find(linear.begin(), linear.end(), id) != linear.end(); });
        // an output's material and mesh bind through a node that names them, as a renderer's
        scene::Document materials;
        for (const graph::Node& n : b->graph.nodes) {
            if (!n.kind.starts_with("Output")) continue;
            const std::uint64_t m = graph_reference_id(*b, n.setting("material", ""));
            const std::uint64_t mesh = n.kind == "OutputMesh" ? graph_reference_id(*b, n.setting("mesh", "")) : 0;
            if (m == 0 && mesh == 0) continue;
            core::json::Object rd;
            const auto hex = [](std::uint64_t id) { char t[24]; std::snprintf(t, sizeof t, "%016llx", static_cast<unsigned long long>(id)); return std::string(t); };
            if (m != 0) rd.emplace_back("material", Value(hex(m)));
            if (mesh != 0) { rd.emplace_back("mesh", Value(hex(mesh))); rd.emplace_back("render_mode", Value(std::string("Mesh"))); }
            scene::Entity& holder = materials.create(n.id, scene::LocalId{});
            holder.components["ParticleRenderer"] = Value(std::move(rd));
        }
        if (textures.empty() && linear.empty() && materials.all().empty()) continue;
        renderer::SinkDocument& sink = emitters.emplace_back();
        sink.label = ref.document + "/" + ref.entity + " " + ref.component + "." + ref.field;
        sink.textures = std::move(textures);
        sink.linear_textures = std::move(linear);
        sink.document = std::move(materials);
        sink.owner_asset = ref.id;
    }
    for (std::size_t k = 0; k < refs.size(); ++k) {
        const ParticleRef ref = refs[k];
        const std::shared_ptr<const assets::AssetRecord> rec = db.lookup(assets::AssetId{ref.id}, nullptr, assets::AssetRequester::component_field(ref.document, ref.entity, ref.component, ref.field));
        std::string text;
        Value v;
        core::json::ParseError perr;
        ParticleAsset asset;
        std::vector<std::string> issues;
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(ref.id));
        const std::string file = rec != nullptr ? db.checked_file(rec->path) : std::string();
        const std::shared_ptr<const ParticleAsset> same = kept != nullptr && rec != nullptr ? unchanged_asset(ref.id, file) : nullptr;
        assets::ReadMarks marks;
        if (same != nullptr) asset = *same;
        else if (rec == nullptr || !platform::read_text(file, text) || !core::json::parse(text, v, perr) || !asset_from_json(v, asset, issues)) {
            error += "particle asset " + std::string(hex) + (rec != nullptr ? " (" + rec->path + ")" : std::string()) + " did not load" + (issues.empty() ? std::string() : ": " + issues.front()) + "; ";
            ok = false;
            continue;
        }
        renderer::SinkDocument& nodes = emitters.emplace_back();
        nodes.label = rec->path;
        for (const ParticleAsset::Node& n : asset.nodes) {
            if (n.components.type() != core::json::Type::Object) continue;
            scene::Entity& e = nodes.document.create(n.name, scene::LocalId{});
            for (const auto& [type, value] : n.components.as_object()) e.components[type] = value;
            particle_refs(rec->path, n.name, e.components, refs);
        }
        if (same != nullptr) continue;
        if (kept != nullptr) kept->push_back(expect_assets(std::span<const std::uint64_t>(&ref.id, 1), asker));
        bind_asset(ref.id, std::move(asset));
        note_read(ref.id, file, std::move(marks));
    }
    return ok;
}
}  // namespace

bool bind_document_assets(assets::Database& db, const scene::Document& doc, std::vector<renderer::SinkDocument>& emitters, std::string& error) {
    return bind_named_assets(db, doc, emitters, nullptr, nullptr, error);
}

namespace {
bool names_effect(std::string_view component) {
    const schema::ReadScope read("vfx");
    const schema::Type* t = schema::find_type(component);
    return t != nullptr && std::any_of(t->fields.begin(), t->fields.end(), [](const schema::Field& f) { return f.kind == schema::Kind::AssetRef && (f.type == kParticlesTag || f.type == kGraphTag); });
}

std::shared_ptr<const void> expect_document(const scene::Document& doc, const std::shared_ptr<const renderer::DocumentAsker>& asker) {
    std::vector<ParticleRef> refs, graphs;
    document_refs(doc, refs, graphs);
    std::vector<std::uint64_t> ids;
    for (const std::vector<ParticleRef>* list : {&refs, &graphs}) for (const ParticleRef& r : *list) ids.push_back(r.id);
    if (!graphs.empty()) for (const GraphTextureOverride& o : document_texture_overrides(doc)) ids.push_back(o.texture);
    return expect_assets(ids, asker);
}

bool read_document(assets::Database& db, const scene::Document& doc, std::vector<renderer::SinkDocument>& emitters, const std::shared_ptr<const renderer::DocumentAsker>& asker,
                   std::vector<std::shared_ptr<const void>>& kept, std::string& error) {
    return bind_named_assets(db, doc, emitters, asker, &kept, error);
}

[[maybe_unused]] const bool g_sink = (renderer::register_document_asset_sink(&bind_document_assets, {&names_effect, &expect_document, &read_document}), true);
}  // namespace

// ---- built-in effects (manual 31, "Built-in effects"): each looks right at game scale as it comes, on the built-in sprites; the
// streaks, droplets and motes take no soft fade, so only the puffs and the GPU storm ask for the camera's depth copy ----
namespace {
constexpr float kTurn = 6.2831853f;

ParticleAsset make(std::string_view name, const ParticleEmitter& main, const ParticleShape& shape, const ParticleRenderer& rd, std::initializer_list<std::pair<const char*, Value>> extra) {
    ParticleAsset a;
    a.name = std::string(name);
    ParticleAsset::Node n;
    n.name = std::string(name);
    core::json::Object comps;
    comps.emplace_back("ParticleEmitter", schema::to_json(*schema::find_type("ParticleEmitter"), &main, node_codec()));
    comps.emplace_back("ParticleShape", schema::to_json(*schema::find_type("ParticleShape"), &shape, node_codec()));
    comps.emplace_back("ParticleRenderer", schema::to_json(*schema::find_type("ParticleRenderer"), &rd, node_codec()));
    for (const auto& [k, v] : extra) comps.emplace_back(k, v);
    n.components = Value(std::move(comps));
    a.nodes.push_back(std::move(n));
    return a;
}
template <typename T> Value json_of(const T& v) { return schema::to_json(*schema::find_type(schema::StructTraits<T>::name), &v, node_codec()); }

// a further emitter of the effect under its root, at `at` in the root's frame; it starts with the root
void child(ParticleAsset& out, std::string_view name, ParticleEmitter main, const ParticleShape& shape, const ParticleRenderer& rd, std::initializer_list<std::pair<const char*, Value>> extra, const schema::Vec3& at = {}) {
    main.play_on_awake = false;
    ParticleAsset::Node n = make(name, main, shape, rd, extra).nodes[0];
    n.parent = 0;
    scene::Transform t;
    t.position = at;
    n.transform = schema::to_json(*schema::find_type("Transform"), &t, node_codec());
    out.nodes.push_back(std::move(n));
}
// one burst at the start of a system that does not loop
void once(ParticleEmitter& e, std::uint32_t lo, std::uint32_t hi) {
    e.loop = false; e.duration = 1; e.emission_rate = constant(0);
    e.bursts.push_back(ParticleBurst{0, lo, hi, 1, 0.01f, 1});
}
ParticleShape upward(float angle, float radius, float rim = 1) {
    ParticleShape s;
    s.kind = ParticleShapeKind::Cone; s.angle = angle; s.radius = radius; s.radius_thickness = rim; s.rotation = {90, 0, 0};
    return s;
}
ParticleShape point() { ParticleShape s; s.enabled = false; return s; }
ParticleRenderer sprite(ParticleSprite which, ParticleBlend blend, float soft, float brightness = 1) {
    ParticleRenderer rd;
    rd.sprite = which; rd.blend = blend; rd.soft_distance = soft; rd.brightness = brightness;
    return rd;
}
// along the velocity: the sprite's own length times `length`, plus `per_speed` seconds of travel
ParticleRenderer stretched(ParticleRenderer rd, float per_speed, float length) {
    rd.render_mode = ParticleRenderMode::Stretch; rd.velocity_scale = per_speed; rd.length_scale = length;
    return rd;
}
ParticleRenderer sorted(ParticleRenderer rd) { rd.sort_mode = ParticleSort::ByDistance; return rd; }
Value fade(std::initializer_list<ColorKey> colors, std::initializer_list<ParticleAlphaKey> alphas) {
    ParticleColorOverLifetime c;
    c.enabled = true; c.color = gradient(colors, alphas);
    return json_of(c);
}
Value fade(std::initializer_list<ParticleAlphaKey> alphas) { return fade({ColorKey{0, {1, 1, 1, 1}}, ColorKey{1, {1, 1, 1, 1}}}, alphas); }
Value grow(float from, float to) {
    ParticleSizeOverLifetime z;
    z.enabled = true; z.x = linear(from, to);
    return json_of(z);
}
// air resistance: the share of its velocity a particle loses per second
Value drag(float per_second) {
    ParticleLimitVelocity l;
    l.enabled = true; l.drag = constant(per_second); l.multiply_drag_by_size = false; l.multiply_drag_by_velocity = false;
    return json_of(l);
}
Value spin(float rate) {
    ParticleRotationOverLifetime r;
    r.enabled = true; r.z = between(-rate, rate);
    return json_of(r);
}
Value turbulence(float strength, float frequency) {
    ParticleNoise n;
    n.enabled = true; n.strength = constant(strength); n.frequency = frequency;
    return json_of(n);
}
}  // namespace

std::vector<std::string> builtin_effects() { return {"fire", "smoke", "sparks", "splash", "wake", "fountain", "gpu-storm", "dust", "burst", "confetti"}; }

bool builtin_effect(std::string_view name, ParticleAsset& out) {
    link_vfx_components();
    using enum ParticleSprite;
    using enum ParticleBlend;
    ParticleEmitter e;  // starts by play on awake; `playing` stays the script's request
    if (name == "fire") {
        e.start_lifetime = between(0.6f, 1.2f); e.start_speed = between(1.0f, 2.5f); e.start_size = between(0.5f, 1.0f); e.max_particles = 400;
        e.start_color = solid({1, 0.6f, 0.2f, 0.4f}); e.emission_rate = constant(120); e.gravity_modifier = constant(-0.2f); e.start_rotation = between(0, kTurn);
        out = make(name, e, upward(12, 0.3f), sprite(Puff, Additive, 0.3f, 1.6f),
                   {{"ParticleColorOverLifetime", fade({ColorKey{0, {1, 0.9f, 0.5f, 1}}, ColorKey{0.5f, {1, 0.4f, 0.1f, 1}}, ColorKey{1, {0.3f, 0.1f, 0.05f, 1}}}, {ParticleAlphaKey{0, 0}, ParticleAlphaKey{0.15f, 1}, ParticleAlphaKey{1, 0}})},
                    {"ParticleSizeOverLifetime", grow(1, 0.3f)}, {"ParticleNoise", turbulence(0.6f, 1.5f)}});
        return true;
    }
    if (name == "smoke") {
        // buoyant puffs that swell, turn and thin out
        e.start_lifetime = between(2.5f, 4); e.start_speed = between(0.4f, 0.9f); e.start_size = between(0.6f, 1.1f); e.max_particles = 200;
        e.start_color = solid({0.62f, 0.62f, 0.64f, 0.6f}); e.emission_rate = constant(18); e.gravity_modifier = constant(-0.03f); e.start_rotation = between(0, kTurn);
        out = make(name, e, upward(14, 0.25f), sorted(sprite(Puff, Alpha, 0.6f)),
                   {{"ParticleColorOverLifetime", fade({ColorKey{0, {1, 1, 1, 1}}, ColorKey{1, {0.75f, 0.75f, 0.75f, 1}}}, {ParticleAlphaKey{0, 0}, ParticleAlphaKey{0.15f, 1}, ParticleAlphaKey{1, 0}})},
                    {"ParticleSizeOverLifetime", grow(0.5f, 2.2f)}, {"ParticleRotationOverLifetime", spin(0.4f)}, {"ParticleNoise", turbulence(0.15f, 0.6f)}, {"ParticleLimitVelocity", drag(0.3f)}});
        return true;
    }
    if (name == "sparks") {
        // a burst of glowing streaks that arc under gravity and cool from white to red
        e.start_lifetime = between(0.35f, 0.8f); e.start_speed = between(3, 8); e.start_size = between(0.09f, 0.16f); e.max_particles = 400;
        e.start_color = solid({1, 0.8f, 0.45f, 1}); e.gravity_modifier = constant(1);
        once(e, 36, 48);
        ParticleShape s;
        s.kind = ParticleShapeKind::Sphere; s.radius = 0.05f;
        out = make(name, e, s, stretched(sprite(Streak, Additive, 0, 6), 0.03f, 1.5f),
                   {{"ParticleColorOverLifetime", fade({ColorKey{0, {1, 1, 0.85f, 1}}, ColorKey{0.4f, {1, 0.7f, 0.3f, 1}}, ColorKey{1, {0.9f, 0.25f, 0.1f, 1}}}, {ParticleAlphaKey{0, 1}, ParticleAlphaKey{0.6f, 1}, ParticleAlphaKey{1, 0}})},
                    {"ParticleSizeOverLifetime", grow(1, 0.4f)}, {"ParticleLimitVelocity", drag(0.6f)}});
        return true;
    }
    if (name == "splash") {
        // the crown: droplets thrown up and out from the rim of the impact, which arc and fall back
        e.start_lifetime = between(0.7f, 1.1f); e.start_speed = between(3.2f, 5.5f); e.start_size = between(0.09f, 0.17f); e.max_particles = 300;
        e.start_color = solid({0.9f, 0.96f, 1, 0.9f}); e.gravity_modifier = constant(1);
        once(e, 44, 56);
        out = make(name, e, upward(32, 0.3f, 0.25f), stretched(sprite(Droplet, Alpha, 0, 1.1f), 0.03f, 1.3f),
                   {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 1}, ParticleAlphaKey{0.7f, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleSizeOverLifetime", grow(1, 0.6f)}, {"ParticleLimitVelocity", drag(0.3f)}});
        // the ring: two ripples that spread flat on the surface, a little above it
        ParticleEmitter ring;
        ring.start_lifetime = between(0.7f, 1.1f); ring.start_speed = constant(0); ring.start_size = between(0.5f, 0.8f); ring.max_particles = 16; ring.start_color = solid({1, 1, 1, 0.55f});
        once(ring, 2, 2);
        ParticleRenderer lying = sprite(Ring, Alpha, 0);
        lying.render_mode = ParticleRenderMode::HorizontalBillboard; lying.max_particle_size = 2;
        child(out, "ring", ring, point(), lying, {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleSizeOverLifetime", grow(0.5f, 4)}}, {0, 0.03f, 0});
        // the mist: a short soft cloud over the impact
        ParticleEmitter mist;
        mist.start_lifetime = between(0.5f, 0.9f); mist.start_speed = between(0.4f, 1.6f); mist.start_size = between(0.35f, 0.7f); mist.max_particles = 64;
        mist.start_color = solid({1, 1, 1, 0.3f}); mist.gravity_modifier = constant(0.15f); mist.start_rotation = between(0, kTurn);
        once(mist, 10, 14);
        child(out, "mist", mist, upward(55, 0.25f), sorted(sprite(Puff, Alpha, 0.35f)),
              {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 0}, ParticleAlphaKey{0.2f, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleSizeOverLifetime", grow(0.7f, 1.8f)}, {"ParticleLimitVelocity", drag(2)}});
        return true;
    }
    if (name == "wake") {
        e.start_lifetime = between(2, 3); e.start_speed = constant(0.2f); e.start_size = between(1, 1.6f); e.max_particles = 600; e.simulation_space = ParticleSpace::World;
        e.start_color = solid({1, 1, 1, 0.6f}); e.emission_rate = constant(0); e.emission_rate_distance = constant(3); e.start_rotation = between(0, kTurn);
        ParticleShape s;
        s.kind = ParticleShapeKind::Edge; s.radius = 1.5f;
        ParticleRenderer lying = sprite(Puff, Alpha, 0);
        lying.render_mode = ParticleRenderMode::HorizontalBillboard; lying.max_particle_size = 2;
        out = make(name, e, s, lying, {{"ParticleSizeOverLifetime", grow(0.6f, 2)}, {"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 0.8f}, ParticleAlphaKey{1, 0}})}});
        return true;
    }
    if (name == "fountain") {
        // a jet of droplets that rises, opens and falls back
        e.start_lifetime = between(1.4f, 1.8f); e.start_speed = between(6.5f, 8); e.start_size = between(0.1f, 0.17f); e.max_particles = 1200;
        e.start_color = solid({0.82f, 0.92f, 1, 0.85f}); e.emission_rate = constant(300); e.gravity_modifier = constant(1);
        out = make(name, e, upward(7, 0.06f), stretched(sprite(Droplet, Alpha, 0, 1.1f), 0.03f, 1.2f),
                   {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 1}, ParticleAlphaKey{0.75f, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleLimitVelocity", drag(0.25f)}});
        return true;
    }
    if (name == "gpu-storm") {
        e.path = ParticlePath::Gpu; e.start_lifetime = between(3, 5); e.start_speed = between(1, 3); e.start_size = between(0.05f, 0.15f); e.max_particles = 100000;
        e.start_color = solid({0.5f, 0.8f, 1, 1}); e.emission_rate = constant(25000); e.simulation_space = ParticleSpace::World;
        ParticleShape s;
        s.kind = ParticleShapeKind::Sphere; s.radius = 6;
        ParticleNoise nz;
        nz.enabled = true; nz.strength = constant(2); nz.frequency = 0.4f; nz.octaves = 2;
        out = make(name, e, s, sprite(Disc, Additive, 0.2f, 1.5f),
                   {{"ParticleNoise", json_of(nz)}, {"ParticleColorOverLifetime", fade({ColorKey{0, {1, 1, 1, 1}}, ColorKey{1, {0.4f, 0.6f, 1, 1}}}, {ParticleAlphaKey{0, 0}, ParticleAlphaKey{0.1f, 1}, ParticleAlphaKey{1, 0}})}});
        return true;
    }
    if (name == "dust") {
        // an impact's dust: puffs pushed out low over the ground, which slow at once, swell and hang
        e.start_lifetime = between(0.6f, 1.2f); e.start_speed = between(0.6f, 2.2f); e.start_size = between(0.3f, 0.6f); e.max_particles = 200;
        e.start_color = solid({0.72f, 0.66f, 0.58f, 0.55f}); e.start_rotation = between(0, kTurn);
        once(e, 14, 20);
        out = make(name, e, upward(80, 0.15f), sorted(sprite(Puff, Alpha, 0.5f)),
                   {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 0}, ParticleAlphaKey{0.1f, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleSizeOverLifetime", grow(0.6f, 1.8f)}, {"ParticleRotationOverLifetime", spin(0.6f)}, {"ParticleLimitVelocity", drag(2.5f)}});
        return true;
    }
    if (name == "burst") {
        // a pickup or a checkpoint: glowing motes that pop outwards and hang, and a ring of light that opens
        e.start_lifetime = between(0.45f, 0.8f); e.start_speed = between(2.5f, 5.5f); e.start_size = between(0.12f, 0.22f); e.max_particles = 200;
        e.start_color = solid({1, 0.9f, 0.55f, 1}); e.gravity_modifier = constant(0.25f);
        once(e, 28, 36);
        ParticleShape s;
        s.kind = ParticleShapeKind::Sphere; s.radius = 0.15f;
        out = make(name, e, s, sprite(Disc, Additive, 0, 3), {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 1}, ParticleAlphaKey{0.5f, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleSizeOverLifetime", grow(1, 0.2f)}, {"ParticleLimitVelocity", drag(2.2f)}});
        ParticleEmitter flash;
        flash.start_lifetime = constant(0.45f); flash.start_speed = constant(0); flash.start_size = constant(0.5f); flash.max_particles = 8; flash.start_color = solid({1, 0.9f, 0.55f, 0.8f});
        once(flash, 1, 1);
        ParticleRenderer halo = sprite(Ring, Additive, 0, 2);
        halo.max_particle_size = 2;
        child(out, "flash", flash, point(), halo, {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleSizeOverLifetime", grow(0.4f, 3.2f)}});
        return true;
    }
    if (name == "confetti") {
        // paper pieces in five colours: thrown up, stopped by the air, then tumbling down slowly
        e.start_lifetime = between(1.8f, 2.8f); e.start_speed = between(4, 8); e.start_size = between(0.1f, 0.16f); e.max_particles = 400;
        e.gravity_modifier = constant(0.3f); e.start_rotation = between(0, kTurn);
        e.start_color = gradient({ColorKey{0.2f, {0.95f, 0.25f, 0.3f, 1}}, ColorKey{0.4f, {1, 0.8f, 0.2f, 1}}, ColorKey{0.6f, {0.3f, 0.8f, 0.4f, 1}}, ColorKey{0.8f, {0.25f, 0.6f, 1, 1}}, ColorKey{1, {0.85f, 0.4f, 0.9f, 1}}}, {ParticleAlphaKey{0, 1}, ParticleAlphaKey{1, 1}});
        e.start_color.mode = ParticleGradientMode::RandomColor; e.start_color.gradient.stepped = true;
        once(e, 70, 90);
        ParticleSizeOverLifetime flip;  // a piece turns its edge to the camera and back
        flip.enabled = true; flip.separate_axes = true;
        flip.x = curve({CurveKey{0, 1, 0, 0}, CurveKey{0.2f, 0.15f, 0, 0}, CurveKey{0.4f, 1, 0, 0}, CurveKey{0.6f, 0.15f, 0, 0}, CurveKey{0.8f, 1, 0, 0}, CurveKey{1, 0.15f, 0, 0}});
        out = make(name, e, upward(28, 0.2f), sorted(sprite(Droplet, Alpha, 0)),
                   {{"ParticleColorOverLifetime", fade({ParticleAlphaKey{0, 1}, ParticleAlphaKey{0.8f, 1}, ParticleAlphaKey{1, 0}})}, {"ParticleSizeOverLifetime", json_of(flip)}, {"ParticleRotationOverLifetime", spin(6)}, {"ParticleNoise", turbulence(0.5f, 0.8f)},
                    {"ParticleLimitVelocity", drag(2)}});
        return true;
    }
    return false;
}

}  // namespace jage::vfx
