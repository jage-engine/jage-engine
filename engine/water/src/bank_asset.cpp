#include "bank_asset.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/assets/assets.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/scene/transform.hpp"
#include "jage/terrain/edit.hpp"

namespace jage::water::detail {
namespace {
using Bytes = std::vector<std::uint8_t>;
constexpr std::string_view kFolder = "water-banks", kExtension = ".jagebanks";
constexpr std::size_t kMaxBytes = 256u << 20;
constexpr std::uint32_t kFormat = 1;

template<class T> bool component(const scene::Entity& e, const char* type, T& t) {
    auto it = e.components.find(type);
    const auto* schema_type = schema::find_type(type);
    std::vector<schema::Issue> issues;
    return schema_type && it != e.components.end() && schema::from_json(*schema_type, it->second, &t, issues, scene::scene_ref_codec());
}

bool load_rule(const BankContext& ctx, Layout& layout, std::string& error) {
    const bool off = layout.name.empty() && !layout.edits.empty();
    if (!off && !bank_name(layout.name)) { error = "invalid bank rule name"; return false; }
    std::string file;
    if (!off && ctx.root && !ctx.root->inside("assets/water/banks/" + layout.name + ".bank.json", file, error)) return false;
    if (!file.empty() && platform::exists(file)) {
        Bytes bytes;
        if (!platform::read_file_bounded(file, 1u<<20, bytes)) { error = "cannot read bank rule " + layout.name; return false; }
        layout.text.assign(bytes.begin(), bytes.end());
    } else if (!off) layout.text = bank_preset(layout.name);
    if (!off && layout.text.empty()) { error = "missing bank rule " + layout.name; return false; }
    if (!off && !read_bank(layout.text, layout.rule, error)) return false;
    scene::PrefabCache cache;
    std::vector<std::string> paths;
    for (const auto& band : layout.rule.bands) paths.insert(paths.end(),band.prefabs.begin(),band.prefabs.end());
    for (const auto& pair : layout.edits) if (!pair.second.removed) paths.push_back(pair.second.prefab);
    for (const auto& path : paths) {
        if (!path.starts_with("prefabs/") || layout.models.contains(path)) continue;
        const auto* doc = ctx.root ? cache.get(ctx.root, path) : nullptr;
        if (!doc) { error = "missing bank prefab " + path; return false; }
        auto& model = layout.models[path];
        for (auto id : doc->all()) {
            const auto& components = doc->find(id)->components;
            const auto it = components.find("MeshRenderer");
            if (it == components.end()) continue;
            const auto* mesh = it->second.find("mesh");
            const auto* material = it->second.find("material");
            if (mesh && material) {
                BankModel part{assets::AssetId::parse(mesh->as_string()).value, assets::AssetId::parse(material->as_string()).value, scene::document_world_matrix(*doc,id)};
                if (part.mesh && part.material) model.push_back(part);
            }
        }
        if (model.empty()) { error = "bank prefab needs a MeshRenderer with a mesh and material: " + path; return false; }
    }
    return true;
}

bool sample(const terrain::EditTile& t, const BankTile& tile, double x, double z, BankGround& g) {
    const auto q = t.head.samples - 1;
    const double step = tile.size / double(q);
    x = std::clamp((x-tile.x)/step, 0.0, double(q));
    z = std::clamp((z-tile.z)/step, 0.0, double(q));
    const auto i = std::min(static_cast<std::uint32_t>(x),q-1), j = std::min(static_cast<std::uint32_t>(z),q-1);
    if (!t.holes.empty() && t.holes[std::size_t{j}*q+i]) return false;
    const auto k = std::size_t{j}*(q+1)+i;
    const auto& h = t.heights;
    const double u = x - double(i), v = z - double(j);
    const double dx = u >= v ? double(h[k+1])-double(h[k]) : double(h[k+q+2])-double(h[k+q+1]);
    const double dz = u >= v ? double(h[k+q+2])-double(h[k+1]) : double(h[k+q+1])-double(h[k]);
    g.height = float(double(h[k])+u*dx+v*dz);
    g.normal = {float(-dx/step),1,float(-dz/step)};
    return true;
}

template<class T> void put(Bytes& out, const T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    auto p = reinterpret_cast<const std::uint8_t*>(&v);
    out.insert(out.end(),p,p+sizeof v);
}
void text(Bytes& out, const std::string& str) {
    put(out, static_cast<std::uint32_t>(str.size()));
    out.insert(out.end(),str.begin(),str.end());
}
struct Reader {
    std::span<const std::uint8_t> bytes;
    template<class T> bool take(T& v) {
        if (bytes.size() < sizeof v) return false;
        std::memcpy(&v,bytes.data(),sizeof v);
        bytes = bytes.subspan(sizeof v);
        return true;
    }
    bool string(std::string& out) {
        std::uint32_t count = 0;
        if (!take(count) || count > bytes.size() || count > (1u<<20)) return false;
        out.assign(reinterpret_cast<const char*>(bytes.data()),count);
        bytes = bytes.subspan(count);
        return true;
    }
};
BankContext context(const scene::Project& project, const scene::Document& doc) {
    BankContext ctx;
    ctx.root = project.resolved_root();
    ctx.cache = project.cache_root();
    ctx.grid = doc.grid();
    ctx.terrain = doc.terrain();
    if (auto* entry = project.document(doc.name())) ctx.directory = entry->path;
    return ctx;
}
bool pack(BankContext ctx, const scene::Project* project, const scene::Document& doc, Bytes& out, std::string& error, const std::atomic<bool>* stop) {
    out.clear();
    Bytes bytes;
    bool first = true;
    for (const auto id : doc.all()) {
        const auto& e = *doc.find(id);
        if (!e.components.contains("Water")) continue;
        BankBody body;
        const auto* name = e.components.at("Water").find("bank_rule");
        const auto* hand = e.components.at("Water").find("bank_edits");
        if ((!name || name->as_string().empty()) && (!hand || hand->as_string().empty())) continue;
        if (!bank_body(doc,id,body)) { error = "a bank needs Water and a river needs Spline and SplineSweep"; return false; }
        if (project && first && !ctx.terrain.set && project->document(doc.name())) {
            scene::Document source;
            std::vector<scene::Issue> issues;
            if (!project->load_document(doc.name(),source,issues,error)) return false;
            ctx.terrain = source.terrain();
            ctx.grid = source.grid();
        }
        first = false;
        if (stop && stop->load()) return false;
        Layout layout;
        if (!build_bank(body,ctx,nullptr,layout,error)) return false;
        if (bytes.empty()) put(bytes,kFormat);
        put(bytes,body.id);
        text(bytes,layout.name); text(bytes,layout.text); text(bytes,write_bank_edits(layout.edits));
        put(bytes,static_cast<std::uint32_t>(layout.models.size()));
        for (const auto& [path, parts] : layout.models) {
            text(bytes,path);
            put(bytes,static_cast<std::uint32_t>(parts.size()));
            for (const auto& p : parts) put(bytes,p);
        }
        put(bytes,static_cast<std::uint32_t>(layout.chunks.size()));
        for (const auto& [cell, chunk] : layout.chunks) {
            const auto data = bank_bytes(*chunk);
            put(bytes,cell); put(bytes,static_cast<std::uint32_t>(data.size()));
            bytes.insert(bytes.end(),data.begin(),data.end());
            if (bytes.size() > kMaxBytes) { error = "over 256 MiB of banks in a scene"; return false; }
        }
    }
    out = std::move(bytes);
    return true;
}
bool bake(const scene::Project& project, const scene::Document& doc, Bytes& out, std::string& error, const std::atomic<bool>* stop) {
    return pack(context(project,doc),&project,doc,out,error,stop);
}
bool unpack(Reader r, BankContext& ctx, std::string& error) {
    std::uint32_t n = 0;
    if (!r.take(n) || n != kFormat) return false;
    while (!r.bytes.empty()) {
        std::uint64_t id = 0;
        auto l = std::make_shared<Layout>();
        std::string edits;
        if (!r.take(id) || !r.string(l->name) || !r.string(l->text) || !r.string(edits) || ctx.packed.contains(id) ||
            (!l->name.empty() && (!bank_name(l->name) || !read_bank(l->text,l->rule,error))) || !read_bank_edits(edits,l->edits,error) || !r.take(n)) return false;
        (void)schema::intern(l->name);
        (void)schema::intern(edits);
        for (std::uint32_t k = 0; k < n; ++k) {
            std::string path;
            std::uint32_t parts = 0;
            if (!r.string(path) || !r.take(parts) || parts > r.bytes.size()/sizeof(BankModel)) return false;
            auto& model = l->models[path];
            model.resize(parts);
            for (auto& m : model) if (!r.take(m)) return false;
        }
        if (!r.take(n)) return false;
        for (std::uint32_t k = 0; k < n; ++k) {
            BankCell cell;
            std::uint32_t size = 0;
            auto chunk = std::make_shared<BankChunk>();
            if (!r.take(cell) || !r.take(size) || size > r.bytes.size() || !read_bank_chunk(r.bytes.first(size),l->rule,*chunk)) return false;
            l->chunks.emplace(cell,std::move(chunk));
            r.bytes = r.bytes.subspan(size);
        }
        ctx.packed.emplace(id,std::move(l));
    }
    return true;
}
scene::SceneBinding prepare(const scene::Project& project, const scene::Document& doc, bool immediate, scene::SceneReads* reads) {
    bool water = false, any = false;
    for (const auto id : doc.all()) {
        const auto& components = doc.find(id)->components;
        const auto it = components.find("Water");
        if (it == components.end()) continue;
        water = true;
        if (auto* hand = it->second.find("bank_edits"); hand && !hand->as_string().empty()) { any = true; break; }
        if (auto* rule = it->second.find("bank_rule"); rule && !rule->as_string().empty()) { any = true; break; }
    }
    if (!water) return {};
    auto asset = std::make_shared<BankAsset>(0);
    if (!any) {
        asset->publish(std::make_shared<BankContext>(context(project,doc)));
        return [asset](ecs::World& w, std::span<const ecs::Entity> rows) {
            for (const auto e : rows) if (w.has<Water>(e)) bind_bank(w,e,asset);
        };
    }
    std::shared_ptr<std::atomic_bool> done;
    if (reads) done = reads->emplace_back(std::make_shared<std::atomic_bool>(false));
    prepare_water_asset(immediate, [asset, ctx = std::make_shared<BankContext>(context(project,doc)), path = scene::scene_file_path(kFolder,doc.name(),kExtension)](std::string& error) {
        std::string file;
        if (ctx->root && ctx->root->inside(path,file,error) && platform::exists(file)) {
            Bytes bytes;
            if (!platform::read_file_bounded(file,kMaxBytes,bytes) || !unpack({bytes},*ctx,error)) { error = "invalid bank data in " + path; return false; }
            ctx->cache.reset();
        }
        asset->publish(ctx);
        return true;
    },std::move(done));
    return [asset](ecs::World& w, std::span<const ecs::Entity> rows) {
        for (const auto e : rows) if (w.has<Water>(e)) bind_bank(w,e,asset);
    };
}
}  // namespace

bool pack_banks(const platform::ResolvedRoot* root, const scene::Document& doc, Bytes& out, std::string& error) {
    BankContext ctx;
    if (root) ctx.root = std::shared_ptr<const platform::ResolvedRoot>(std::shared_ptr<const platform::ResolvedRoot>{},root);
    return pack(std::move(ctx),nullptr,doc,out,error,nullptr);
}
bool unpack_banks(std::span<const std::uint8_t> bytes, scene::SceneBinding& bind, std::string& error) {
    auto ctx = std::make_shared<BankContext>();
    if (bytes.size() > kMaxBytes || !unpack({bytes},*ctx,error) || ctx->packed.empty()) { error = "invalid bank section"; return false; }
    auto asset = std::make_shared<BankAsset>(0);
    asset->publish(ctx);
    bind = [asset](ecs::World& w, std::span<const ecs::Entity> rows) {
        for (const auto e : rows) if (w.has<Water>(e)) bind_bank(w,e,asset);
    };
    return true;
}

bool bank_body(const scene::Document& doc, scene::LocalId id, BankBody& body) {
    const auto* e = doc.find(id);
    if (!e || !component(*e,"Water",body.water)) return false;
    body.matrix = scene::document_world_matrix(doc,id);
    body.id = e->stable;
    if (body.water.kind == WaterKind::River) return component(*e,"Spline",body.path) && component(*e,"SplineSweep",body.sweep);
    LakeOutline outline;
    if (component(*e, "LakeOutline", outline)) {
        const auto& m = body.matrix;
        body.outline = std::make_shared<LakeShape>(lake_shape(outline, {std::hypot(m.m[0], m.m[2]), std::hypot(m.m[8], m.m[10])}));
    }
    return true;
}

bool build_bank(const BankBody& body, const BankContext& ctx, const Layout* old, Layout& out, std::string& error) {
    JAGE_PROFILE_ZONE("water.bank.build", "water");
    auto& edits = out.edits;
    if (!read_bank_edits(schema::intern_text(body.water.bank_edits),edits,error)) return false;
    out.name = schema::intern_text(body.water.bank_rule);
    if (const auto baked = ctx.packed.find(body.id); baked != ctx.packed.end() && baked->second->name == out.name) {
        const auto& source = *baked->second;
        out.text = source.text; out.rule = source.rule; out.models = source.models;
        if (!old) old = &source;
    } else if (!load_rule(ctx,out,error)) return false;
    spline::SweepMesh river;
    const bool ribbon = body.water.kind == WaterKind::River;
    if (ribbon) river = spline::sweep_mesh(spline::Curve::from(body.path),spline::sweep_params(body.sweep));
    std::vector<BankEdge> edges;
    if (body.outline && !ribbon) {
        if (!body.outline->error.empty()) { error = body.outline->error; return false; }
        const auto& m = body.matrix;
        const float side = m.m[0] * m.m[10] > m.m[2] * m.m[8] ? -1.0f : 1.0f;
        const auto top = [&](Vec2 p) { return m.transform_point({p.x, body.water.size.y / 2, p.y}); };
        for (const auto& edge : body.outline->edges) edges.push_back({top(edge.a), top(edge.b), side, Bend::Any});
    } else edges = bank_edges(body.matrix,body.water.size,ribbon ? &river : nullptr);
    for (const auto& edge : edges) {
        const double x = double(edge.a.x)-double(edge.b.x), z = double(edge.a.z)-double(edge.b.z);
        out.metres += std::sqrt(x*x+z*z);
    }
    if (edges.empty()) { error = "a bank needs a lake or a river ribbon with two rings"; return false; }
    auto& plan = out.plan;
    plan = plan_bank(out.rule,body.id,body.water.bank_seed,out.name.empty() ? std::span<const BankEdge>{} : std::span<const BankEdge>(edges),edits,(ctx.terrain.set || ctx.streamed) ? &ctx.grid : nullptr);
    if (out.name.empty() && plan.empty()) return true;
    if (plan.empty()) { error = "bank lies outside the supported grid"; return false; }
    for (const auto& [cell,tile] : plan) {
        const auto x = static_cast<std::uint32_t>(cell.x), z = static_cast<std::uint32_t>(cell.z);
        if ((ctx.terrain.set || ctx.streamed) && (x >= ctx.grid.count_x || z >= ctx.grid.count_z)) continue;
        if (old) {
            const auto it = old->chunks.find(cell);
            if (it != old->chunks.end() && it->second->source == tile.source) { out.chunks.emplace(cell,it->second); continue; }
        }
        if (ctx.streamed) continue;
        terrain::EditTile ground;
        BankSample height;
        std::uint64_t digest = tile.source;
        if (ctx.terrain.set) {
            std::string folder;
            if (!ctx.root || !ctx.root->inside(ctx.directory + "/chunks/" + ctx.grid.key_of(x,z),folder,error) ||
                !terrain::read_edit_tile(folder,ctx.terrain,ctx.grid,x,z,ground,error,ctx.root.get())) return false;
            terrain::round_sculpted(ground.sculpt,ctx.terrain,ground.heights);
            digest = core::xxh64(ground.heights.data(),ground.heights.size()*sizeof(float),digest);
            if (!ground.holes.empty()) digest = core::xxh64(ground.holes.data(),ground.holes.size(),digest);
            height = [&](double u, double v, BankGround& g) { return sample(ground,tile,u,v,g); };
        }
        auto chunk = std::make_shared<BankChunk>();
        const std::string relative = "derived/water-banks/" + std::to_string(kFormat) + "/" + scene::stable_ref_text(digest);
        Bytes data;
        std::string path, why;
        if (!(ctx.cache && ctx.cache->inside(relative,path,why) && platform::read_file_bounded(path,kMaxBytes,data) &&
              read_bank_chunk(data,out.rule,*chunk) && chunk->source == tile.source)) {
            *chunk = lay_bank(out.rule,tile,edits,height,ctx.terrain.set ? ctx.terrain.samples-1 : 0);
            if (ctx.cache) (void)ctx.cache->write_file(relative,bank_bytes(*chunk),path,why,true);
        }
        out.chunks.emplace(cell,std::move(chunk));
    }
    return true;
}

BankChunk from_tile(const Layout& layout, BankCell cell, const scene::WorldTerrain& block,
                    std::span<const std::uint16_t> codes, std::span<const std::uint8_t> surface) {
    const auto it = layout.plan.find(cell);
    const auto n = block.samples;
    if (it == layout.plan.end() || n < 2 || codes.size() != std::size_t{n+2}*(n+2) || surface.size() != std::size_t{n+1}*(n+1)) return {};
    terrain::EditTile data;
    data.head.samples = n;
    data.heights.resize(std::size_t{n}*n);
    data.holes.resize(std::size_t{n-1}*(n-1));
    for (std::size_t j = 0; j < n; ++j) for (std::size_t i = 0; i < n; ++i) {
        data.heights[j*n+i] = float(block.base + block.quantum*codes[(j+1)*(n+2)+i+1]);
        if (j+1 < n && i+1 < n) data.holes[j*(n-1)+i] = surface[(j+1)*(n+1)+i+1] == terrain::kCutQuad;
    }
    const BankTile& tile = it->second;
    return lay_bank(layout.rule,tile,layout.edits,[&](double x,double z,BankGround& g) { return sample(data,tile,x,z,g); },n-1);
}

void register_banks() { scene::add_scene_file({kFolder,kExtension,&bake,&prepare}); }
}  // namespace jage::water::detail
