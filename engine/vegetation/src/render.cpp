#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <tuple>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/schema/types.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/terrain/render.hpp"
#include "jage/vegetation/drawn.hpp"
#include "jage/vegetation/render.hpp"
#include "casters.hpp"
#include "front_bend.hpp"
#include "gpu_stage.hpp"
#include "project_view.hpp"

namespace jage::vegetation {
namespace rn = renderer;

namespace {
constexpr std::uint32_t kHeadWords = 20, kNone = 0xFFFFFFFFu;
// every live vegetation renderer, so VegetationRenderer::of finds the one a renderer draws through
std::vector<VegetationRenderer*>& live() { static std::vector<VegetationRenderer*> v; return v; }
std::mutex& live_mutex() { static std::mutex m; return m; }
std::uint32_t fbits(float f) noexcept { return std::bit_cast<std::uint32_t>(f); }
constexpr std::size_t kReliefHeadWords = 28;  // of TerrainRenderer::ground_relief
std::string class_name(std::size_t c) { return "class " + std::to_string(c); }
std::string plant_name(const VegetationPlant& p, std::size_t row) {
    const std::string_view n = schema::intern_text(p.name);
    return "plant " + (n.empty() ? std::to_string(row) : "'" + std::string(n) + "' (row " + std::to_string(row) + ")");
}
// The first plant row that draws a mesh
std::size_t plant_of_mesh(const Table& t, std::uint64_t id) noexcept {
    for (std::size_t p = 0; p < t.plants.size(); ++p)
        for (std::uint32_t l = 0; l < t.plants[p].levels; ++l) if (t.key_meshes[t.plants[p].first_key + l].mesh == id) return p;
    return 0;
}
std::string texture_kind(const PlantTexture& t) {
    static constexpr const char* kRoles[] = {"colour", "normal", "roughness", "metallic", "mask", "height", "emission", "data"};
    const auto r = static_cast<std::size_t>(t.role);
    return std::string(r < std::size(kRoles) ? kRoles[r] : "data") + (t.srgb ? ", sRGB" : ", linear");
}
}  // namespace

bool check_class_limits(const Table& t, std::span<const std::uint32_t> key_layouts, bool slots, std::string& error) {
    const VegetationTable& s = t.source;
    for (std::size_t c = 0; c < s.classes.size(); ++c) {
        std::uint32_t arrays = 0;
        for (std::uint32_t a = 0; a < kClassArrays; ++a) {
            const std::string_view name = schema::intern_text(s.classes[c].arrays[a]);
            if (name.empty() && s.classes[c].arrays[a].empty()) break;
            ++arrays;
            const std::size_t at = c * kClassArrays + a;
            const std::size_t layers = at < t.layers.size() ? t.layers[at].size() : 0;
            if (layers > kMaxLayers) {
                error = class_name(c) + " array " + std::string(name) + " holds " + std::to_string(layers) + " layers: the " + std::to_string(kMaxLayers + 1) + "th is refused, at most " + std::to_string(kMaxLayers);
                return false;
            }
        }
        if (slots && arrays > 3) { error = class_name(c) + " reads " + std::to_string(arrays) + " texture arrays: a texture slots device gives a class 3"; return false; }
    }
    std::vector<std::uint32_t> first(s.classes.size(), kNone), first_key(s.classes.size(), kNone);
    for (std::size_t p = 0; p < t.plants.size(); ++p) {
        const CompiledPlant& cp = t.plants[p];
        for (std::uint32_t l = 0; l < cp.levels; ++l) {
            const std::uint32_t k = cp.first_key + l;
            if (k >= key_layouts.size() || cp.class_row >= first.size()) continue;
            if (first[cp.class_row] == kNone) { first[cp.class_row] = key_layouts[k]; first_key[cp.class_row] = k; continue; }
            if (key_layouts[k] != first[cp.class_row]) {
                error = class_name(cp.class_row) + " mixes vertex layouts: " + plant_name(s.plants[p], p) + " level " + std::to_string(l) + " has layout " + std::to_string(key_layouts[k]) +
                        ", key " + std::to_string(first_key[cp.class_row]) + " of the class layout " + std::to_string(first[cp.class_row]) + "; a class draws one vertex layout";
                return false;
            }
        }
    }
    return true;
}

bool prepare_table(const Table& t, const BakeSources& src, PreparedTable& out, std::string& error) {
    const VegetationTable& s = t.source;
    out.classes.assign(s.classes.size(), {});
    for (std::size_t c = 0; c < s.classes.size(); ++c) {
        const VegetationClass& k = s.classes[c];
        PreparedTable::Class& ready = out.classes[c];
        core::json::Value& json = ready.json;
        std::string why;
        if (!src.material || !src.material(k.material.id, json, ready.graph, ready.reference, ready.assets_dir, why)) { error = class_name(c) + ": its material " + std::to_string(k.material.id) + " did not load" + (why.empty() ? "" : ": " + why); return false; }
        if (!ready.assets_dir.empty()) (void)rn::project_graph_guids(ready.assets_dir);  // read here, not by the bake on the frame thread
        if (src.image)
            for (const std::string& file : rn::graph_texture_references(ready.graph, json))
                if (assets::Image image; src.image(file, image)) ready.images.emplace(file, std::move(image));
        if (json.type() != core::json::Type::Object) json = core::json::Value(core::json::Object{});
        const core::json::Value* textures = json.find("textures");
        if (textures == nullptr || textures->type() != core::json::Type::Object) {
            json.as_object().emplace_back("textures", core::json::Value(core::json::Object{}));
        }
        for (std::uint32_t a = 0; a < kClassArrays; ++a) {
            const std::string name(schema::intern_text(k.arrays[a]));
            if (name.empty()) break;
            const std::vector<std::uint64_t>& ids = t.layers[c * kClassArrays + a];
            if (ids.empty()) continue;
            std::vector<assets::Image> images(ids.size());
            std::vector<PlantTexture> imports(ids.size());
            for (std::size_t i = 0; i < ids.size(); ++i)
                if (!src.texture || !src.texture(ids[i], images[i], imports[i], why)) { error = class_name(c) + " array " + name + ": texture " + std::to_string(ids[i]) + " did not load" + (why.empty() ? "" : ": " + why); return false; }
            const PlantTexture& as = imports[0];
            for (std::size_t i = 1; i < ids.size(); ++i)
                if (imports[i].srgb != as.srgb || imports[i].role != as.role) {
                    error = class_name(c) + " array " + name + " mixes texture " + std::to_string(ids[0]) + " (" + texture_kind(as) + ") and texture " + std::to_string(ids[i]) + " (" + texture_kind(imports[i]) + "): an array holds one role and colour space";
                    return false;
                }
            for (std::size_t i = 0; i < ids.size(); ++i)
                if (!rn::prepare_material_image(images[i], as.srgb, as.role, assets::TextureCompression::Normal, name, std::to_string(ids[i]), why)) { error = class_name(c) + " array " + name + ": " + why; return false; }
            const std::uint32_t side = std::clamp<std::uint32_t>(k.array_texels, 16, 4096);
            const rhi::Format format = rn::TextureStore::array_format_for(images, as.srgb, as.role);
            std::vector<assets::TextureBlob> blobs;
            blobs.reserve(images.size());
            for (std::size_t i = 0; i < images.size(); ++i) blobs.push_back(rn::TextureStore::build_array_slice_blob(images[i], side, side, format, imports[i].mips, as.role, assets::MipBuildCause::Other));
            ready.arrays[a].layers = std::move(blobs);
        }
    }
    return true;
}

namespace {
std::string class_array_key(std::string_view key, std::size_t c, std::string_view name) { return std::string(key) + "/class" + std::to_string(c) + "/" + std::string(name); }

// A bake of its own: a changed table never finds the arrays of the one before it, and two can live in one renderer.
std::string own_key() {
    static std::atomic<std::uint64_t> bakes{0};
    return "vegetation#" + std::to_string(bakes.fetch_add(1, std::memory_order_relaxed));
}

void drop_bake(rn::Renderer& rnd, const TableBake& bake) {
    for (const ClassBake& c : bake.classes) {
        if (c.material != 0) (void)rnd.materials().remove(std::string(rnd.materials().key_of(c.material)));
        for (const std::uint32_t a : c.arrays) if (a != 0) (void)rnd.textures().remove(std::string(rnd.textures().key_of(a)));
    }
}

// Resolve the chosen key once for camera and sun, leaving each place's height and rank choice alone.
std::uint32_t resident_plant_mesh(rn::Renderer& rnd, const Table& table, const CompiledPlant& plant, std::uint32_t wanted, bool& whole) {
    const auto mesh = [&](std::uint32_t l) {
        const auto key = plant.first_key + l;
        return key < table.key_meshes.size() ? rnd.bound_mesh(table.key_meshes[key].mesh) : 0u;
    };
    if (!plant.own) return mesh(wanted);
    const auto chosen = rn::resident_level(wanted, plant.levels, [&](auto l) {
        const auto* entry = rnd.meshes().mesh(mesh(l));
        return entry && !entry->lods.empty();
    });
    if (chosen != wanted) whole = false;
    return chosen != kNone ? mesh(chosen) : 0;
}

// The keys of a table whose plant meshes are bound, each class's vertex layout, and every limit of check_class_limits.
bool bake_keys(rn::Renderer& rnd, const Table& t, TableBake& out, std::string& error) {
    out = TableBake{};
    const VegetationTable& s = t.source;
    out.keys.resize(t.keys);
    std::vector<std::uint32_t> layouts(t.keys, 0);
    for (std::size_t p = 0; p < t.plants.size(); ++p) {
        const CompiledPlant& cp = t.plants[p];
        const std::uint32_t chain = cp.own ? 1u : cp.levels;
        for (std::uint32_t l = 0; l < cp.levels; ++l) {
            const std::uint32_t k = cp.first_key + l;
            if (k >= out.keys.size() || k >= t.key_meshes.size()) continue;
            const auto [id, step] = t.key_meshes[k];
            bool whole = true;
            const std::uint32_t mesh = resident_plant_mesh(rnd, t, cp, l, whole);
            const rn::GpuMesh* m = rnd.meshes().mesh(mesh);
            if (mesh == 0 || m == nullptr) { error = plant_name(s.plants[p], p) + ": its mesh " + std::to_string(id) + " is not bound"; return false; }
            if (m->lods.empty() || (m->lods.size() < chain && !m->partial && !rnd.levels_beside())) { error = plant_name(s.plants[p], p) + " draws " + std::to_string(cp.levels) + " levels, its mesh has " + std::to_string(m->lods.size()); return false; }
            const auto slot = m->resident_slot(step);
            out.keys[k] = KeyBake{mesh, slot, static_cast<std::uint32_t>(p), cp.class_row, m->lods[slot].page};
            layouts[k] = m->layout;
        }
    }
    if (!check_class_limits(t, layouts, rnd.device().capabilities().binding == rhi::BindingModel::TextureSlots, error)) return false;
    out.classes.resize(s.classes.size());
    for (std::size_t c = 0; c < s.classes.size(); ++c)
        for (std::size_t kk = 0; kk < out.keys.size(); ++kk) if (out.keys[kk].class_row == c) { out.classes[c].layout = layouts[kk]; break; }
    return true;
}

// One class's material over its arrays, which are made here unless the store has them.
bool bake_class(rn::Renderer& rnd, const Table& t, const BakeSources& src, std::string_view key, std::size_t c, const PreparedTable::Class& ready, ClassBake& cb, std::string& error) {
    const VegetationClass& k = t.source.classes[c];
    const bool slots = rnd.device().capabilities().binding == rhi::BindingModel::TextureSlots;
    core::json::Value json = ready.json;
    const shadergraph::Graph& graph = ready.graph;
    const std::string& reference = ready.reference;
    const std::string& assets_dir = ready.assets_dir;
    core::json::Value* textures = json.find("textures");
    for (std::uint32_t a = 0; a < kClassArrays; ++a) {
        const std::string name(schema::intern_text(k.arrays[a]));
        if (name.empty()) break;
        if (ready.arrays[a].layers.empty()) continue;
        const std::string array_key = class_array_key(key, c, name);
        cb.arrays[a] = rnd.textures().add_encoded_array(array_key, ready.arrays[a].layers);
        if (cb.arrays[a] == 0) { error = class_name(c) + " array " + name + ": the texture array of " + std::to_string(ready.arrays[a].layers.size()) + " layers was refused"; return false; }
        core::json::Object& to = textures->as_object();
        std::erase_if(to, [&](const auto& e) { return e.first == name; });
        to.emplace_back(name, core::json::Value(array_key));
    }
    shadergraph::GenerateOptions options;
    options.domain = shadergraph::ShaderDomain::Vegetation;
    options.label = reference;
    if (!assets_dir.empty()) {
        const std::shared_ptr<const rn::GraphGuidMap> guids = rn::project_graph_guids(assets_dir);
        // the graph's own files lie beside it, as every material's do
        std::string path, why;
        const std::string folder = rn::resolve_material_graph_path(assets_dir, reference, path, why) ? std::string(platform::parent_path(path)) : assets_dir;
        options.resolve_subgraph = shadergraph::folder_subgraph_resolver(folder, guids);
        options.resolve_include = shadergraph::folder_include_resolver(folder, guids);
    }
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader load = [&](const std::string& ref, assets::Image& image) {
        if (const auto it = ready.images.find(ref); it != ready.images.end()) { image = it->second; return true; }
        return src.image && src.image(ref, image);
    };
    // the textures a class reads are its own to keep, also one a scene's material added first
    rn::TextureStore::TouchLog touched;
    rnd.textures().set_touch_log(&touched);
    cb.material = rn::add_graph_material(rnd.materials(), rnd.textures(), std::string(key) + "/class" + std::to_string(c), graph, reference, json, load, options, issues);
    rnd.textures().set_touch_log(nullptr);
    const std::string under_key = std::string(key) + "/";
    for (const std::string& texture : touched.read) if (!texture.starts_with(under_key)) rnd.pin_texture(texture);
    for (const std::string& texture : touched.added) if (!texture.starts_with(under_key)) rnd.pin_texture(texture);
    if (!rn::is_vegetation_graph_shader(rnd.materials().shader_of(cb.material))) {
        error = class_name(c) + ": its graph " + reference + " did not generate for the vegetation domain" + (issues.empty() ? "" : ": " + issues.front());
        return false;
    }
    if (slots) {
        std::uint32_t own = 0;
        for (const shadergraph::Property& p : graph.properties) own += p.type == shadergraph::PropertyType::Texture2D && p.declaration != shadergraph::Declaration::Global ? 1u : 0u;
        if (own > 3) { error = class_name(c) + " reads " + std::to_string(own) + " own 2D textures: a texture slots device gives a class 3"; return false; }
    }
    const rn::GpuMaterial* rec = rnd.materials().record(cb.material);
    const bool clipped = rec != nullptr && (rec->flags & rn::kAlphaClip) != 0u;
    const bool both = rnd.materials().double_sided(cb.material);
    cb.contact = k.contact_shadows == VegetationContactShadows::On || (k.contact_shadows == VegetationContactShadows::Auto && !(clipped && both));
    cb.surface = k.tint == VegetationTint::Surface;
    return true;
}
}  // namespace

bool bake_table(rn::Renderer& rnd, const Table& t, const BakeSources& src, std::string_view key, TableBake& out, std::string& error, const PreparedTable* prepared) {
    if (!bake_keys(rnd, t, out, error)) return false;
    PreparedTable here;
    if (prepared == nullptr) {
        if (!prepare_table(t, src, here, error)) return false;
        prepared = &here;
    }
    for (std::size_t c = 0; c < out.classes.size(); ++c) if (!bake_class(rnd, t, src, key, c, prepared->classes[c], out.classes[c], error)) return false;
    return true;
}

namespace {
// A mesh of the table's plants, which is not bound yet.
bool bind_plant_mesh(rn::Renderer& rnd, const Table& t, std::uint64_t id, const PrimitiveLoader& load, const LevelDeriver& derive, std::string& error) {
    const std::size_t p = plant_of_mesh(t, id);
    const std::uint32_t levels = std::max(1u, mesh_levels(t, id));
    char hex[24], key[48];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    std::snprintf(key, sizeof key, "%s/levels%u", hex, levels);
    if (rnd.meshes().find(key) == 0) {
        assets::MeshPrimitive prim;
        core::Sha256 hash{};
        std::string why;
        if (!load || !load(id, prim, hash, why)) { error = plant_name(t.source.plants[p], p) + ": its mesh " + hex + " did not load: " + why; return false; }
        if (levels == 1) {
            (void)rnd.meshes().add_primitive(key, prim);
        } else {
            const assets::MeshTarget target = assets::MeshTarget::with_levels(levels);
            assets::MeshBlob blob;
            if (derive) { if (!derive(prim, hash, target, blob, why)) { error = plant_name(t.source.plants[p], p) + ": the levels of its mesh " + hex + " did not derive: " + why; return false; } }
            else blob = assets::build_lod_chain(prim, target);
            const bool later = rnd.levels_beside() && blob.lods.size() == 1;
            if (blob.lods.size() < levels && !later) {
                error = plant_name(t.source.plants[p], p) + " draws " + std::to_string(levels) + " levels, its mesh " + hex + " derives " + std::to_string(blob.lods.size());
                return false;
            }
            if (!later) blob.lods.resize(levels);
            const std::uint32_t entry = rnd.meshes().add(key, blob);
            if (later) rnd.want_levels({id, hash, {entry}, levels, key});
        }
    }
    rnd.bind_mesh(id, rnd.meshes().find(key));
    rnd.own_asset(id, rn::Renderer::AssetOwner::Caller);
    return true;
}
}  // namespace

bool bind_plant_meshes(rn::Renderer& rnd, const Table& t, const PrimitiveLoader& load, const LevelDeriver& derive, std::string& error) {
    for (const std::uint64_t id : drawn_meshes(t)) {
        // a scene may have bound it first: the plants hold it from here on
        if (rnd.bound_mesh(id) != 0) rnd.own_asset(id, rn::Renderer::AssetOwner::Caller);
        else if (!bind_plant_mesh(rnd, t, id, load, derive, error)) return false;
    }
    return true;
}

namespace {
void fill_sources(assets::Database& db, const rn::ProjectTextureLoaders& loaders, BakeSources& out) {
    const std::string assets = db.assets_dir();
    out.image = loaders.load;
    out.material = [&db, assets](std::uint64_t id, core::json::Value& json, shadergraph::Graph& graph, std::string& reference, std::string& dir, std::string& why) {
        const std::shared_ptr<const assets::AssetRecord> rec = db.find(assets::AssetId{id});
        if (rec == nullptr) { why = "no asset of that id"; return false; }
        std::string text;
        core::json::ParseError pe;
        const std::string file = db.checked_file(rec->path);
        if (file.empty() || !platform::read_text(file, text) || !core::json::parse(text, json, pe)) { why = rec->path + " does not read as JSON"; return false; }
        const core::json::Value* g = json.find("graph");
        if (g == nullptr || g->type() != core::json::Type::String) { why = rec->path + " names no graph"; return false; }
        dir = assets;
        reference = g->as_string();
        const std::string source = db.checked_file(reference);
        if (source.empty()) { why = "cannot read " + platform::join(assets, reference); return false; }
        return shadergraph::load_graph(source, graph, why);
    };
    out.texture = [&db, loaders](std::uint64_t id, assets::Image& image, PlantTexture& import, std::string& why) {
        const std::shared_ptr<const assets::AssetRecord> rec = db.find(assets::AssetId{id});
        if (rec == nullptr) { why = "no asset of that id"; return false; }
        if (!loaders.load || !loaders.load(rec->path, image)) { why = rec->path + " did not load"; return false; }
        rn::MaterialTextureImport imp;
        if (loaders.load_import && loaders.load_import(rec->path, imp)) import.mips = imp.mips;
        import.role = imp.normal_map ? assets::TextureRole::Normal : imp.role;
        // an import that names no colour space: colour and emission sample in sRGB, every data map linear
        import.srgb = imp.srgb >= 0 ? imp.srgb == 1 : import.role == assets::TextureRole::Color || import.role == assets::TextureRole::Emissive;
        return true;
    };
}
}  // namespace

bool prepare_project_table(assets::Database& db, const Table& t, PreparedTable& out, std::string& error, bool levels_beside) {
    BakeSources src;
    fill_sources(db, rn::project_texture_loaders(db), src);
    if (!prepare_table(t, src, out, error)) return false;
    const assets::KeepModels keep;
    for (const std::uint64_t id : drawn_meshes(t)) {
        if (out.meshes.contains(id)) continue;
        PreparedTable::Mesh m;
        std::string why;
        if (!assets::load_model_primitive(db, assets::AssetId{id}, m.primitive, m.hash, why)) continue;  // the bind names it with its reason
        const std::uint32_t levels = std::max(1u, mesh_levels(t, id));
        if (levels > 1) {
            const assets::MeshTarget target = assets::MeshTarget::with_levels(levels);
            if (!levels_beside || assets::mesh_derived(db.derivations(), m.hash, m.primitive.name, target)) (void)assets::derive_mesh(db.derivations(), m.primitive, m.hash, target, m.levels, why);
        }
        out.meshes.emplace(id, std::move(m));
    }
    return true;
}

namespace {
// A project's plant meshes: what a job prepared, else read and derived here.
PrimitiveLoader project_primitives(assets::Database& db, const PreparedTable* prepared) {
    return [&db, prepared](std::uint64_t id, assets::MeshPrimitive& prim, core::Sha256& hash, std::string& why) {
        if (prepared != nullptr) if (const auto it = prepared->meshes.find(id); it != prepared->meshes.end()) { prim = it->second.primitive; hash = it->second.hash; return true; }
        return assets::load_model_primitive(db, assets::AssetId{id}, prim, hash, why);
    };
}
LevelDeriver project_levels(rn::Renderer& rnd, assets::Database& db, const PreparedTable* prepared) {
    return [&db, &rnd, prepared](const assets::MeshPrimitive& prim, const core::Sha256& hash, const assets::MeshTarget& target, assets::MeshBlob& blob, std::string& why) {
        if (prepared != nullptr)
            for (const auto& [id, m] : prepared->meshes)
                if (m.hash == hash && m.primitive.name == prim.name && m.levels.lods.size() >= target.lod_levels) { blob = m.levels; return true; }
        if (rnd.levels_beside() && !assets::mesh_derived(db.derivations(), hash, prim.name, target)) { blob = assets::full_level(prim); return true; }
        return assets::derive_mesh(db.derivations(), prim, hash, target, blob, why);
    };
}
}  // namespace

bool project_bake_sources(rn::Renderer& rnd, assets::Database& db, const Table& t, BakeSources& out, std::string& error, const PreparedTable* prepared) {
    const assets::KeepModels keep;
    if (!bind_plant_meshes(rnd, t, project_primitives(db, prepared), project_levels(rnd, db, prepared), error)) return false;
    fill_sources(db, rn::project_texture_loaders(db, rnd), out);
    return true;
}

struct TableStart::Impl {
    rn::Renderer& rnd;
    const Table& table;
    const PreparedTable& prepared;
    const std::string key;
    const PrimitiveLoader primitives;
    const LevelDeriver levels;
    BakeSources sources{};
    TableBake bake{};
    struct Array { std::string key; const std::vector<assets::TextureBlob>* layers; std::shared_ptr<rn::TextureStore::StagedArray> staged; };
    std::vector<Array> arrays{};
    std::uint32_t mip_limit = 0;
    jobs::Counter laid_out{};
    std::vector<std::uint64_t> meshes = drawn_meshes(table);
    std::size_t mesh = 0, array = 0, class_row = 0;
    bool keyed = false, taken = false;
};

TableStart::TableStart(rn::Renderer& r, assets::Database& db, const Table& table, const PreparedTable& prepared, std::string_view key)
    : impl_(new Impl{.rnd = r, .table = table, .prepared = prepared, .key = key.empty() ? own_key() : std::string(key), .primitives = project_primitives(db, &prepared), .levels = project_levels(r, db, &prepared), .mip_limit = r.textures().mip_limit()}) {
    Impl& m = *impl_;
    fill_sources(db, rn::project_texture_loaders(db, r), m.sources);
    for (std::size_t c = 0; c < prepared.classes.size() && c < table.source.classes.size(); ++c)
        for (std::uint32_t a = 0; a < kClassArrays; ++a) {
            const std::vector<assets::TextureBlob>& layers = prepared.classes[c].arrays[a].layers;
            if (layers.empty()) continue;
            std::string name = class_array_key(m.key, c, schema::intern_text(table.source.classes[c].arrays[a]));
            if (r.textures().find(name) == 0) m.arrays.push_back({std::move(name), &layers, nullptr});
        }
    const bool any_thread = r.device().capabilities().binding != rhi::BindingModel::TextureSlots;  // makes textures and lists on it
    const auto run = [&m, any_thread, &textures = std::as_const(r.textures())] {
        JAGE_PROFILE_ZONE("vegetation.stage-arrays", "vegetation");
        for (Impl::Array& a : m.arrays) {
            a.staged = textures.stage_encoded_array(*a.layers, m.mip_limit);
            if (any_thread && a.staged != nullptr) textures.record_staged_array(*a.staged);
        }
    };
    if (m.arrays.empty()) return;
    if (!jobs::started()) { run(); return; }
    jobs::run(jobs::JobDesc{.name = "vegetation.stage", .subsystem = "vegetation", .fn = run, .signal = &m.laid_out, .top_level = true, .background = true});
}
TableStart::~TableStart() {
    Impl& m = *impl_;
    jobs::wait(m.laid_out);
    if (m.taken) return;
    for (const Impl::Array& a : m.arrays) (void)m.rnd.textures().remove(a.key);
    drop_bake(m.rnd, m.bake);
}

TableStart::Step TableStart::step(std::string& error) {
    Impl& m = *impl_;
    while (m.mesh < m.meshes.size() && m.rnd.bound_mesh(m.meshes[m.mesh]) != 0) m.rnd.own_asset(m.meshes[m.mesh++], rn::Renderer::AssetOwner::Caller);
    if (m.mesh < m.meshes.size()) return bind_plant_mesh(m.rnd, m.table, m.meshes[m.mesh++], m.primitives, m.levels, error) ? Step::Made : Step::Failed;
    if (!m.keyed) {
        if (!bake_keys(m.rnd, m.table, m.bake, error)) return Step::Failed;
        m.keyed = true;
    }
    if (m.array < m.arrays.size()) {
        if (!m.laid_out.done()) return Step::Waits;
        // null, or laid out for another mip limit: the class makes it from its layers
        if (Impl::Array& a = m.arrays[m.array++]; a.staged != nullptr && m.mip_limit == m.rnd.textures().mip_limit()) {
            (void)m.rnd.textures().add_encoded_array(a.key, *a.staged);
            a.staged.reset();
        }
        return Step::Made;
    }
    if (m.class_row == m.bake.classes.size()) return Step::Done;
    const std::size_t c = m.class_row++;
    return bake_class(m.rnd, m.table, m.sources, m.key, c, m.prepared.classes[c], m.bake.classes[c], error) ? Step::Made : Step::Failed;
}

bool TableStart::run(std::int64_t slice_ns, std::string& error) {
    JAGE_PROFILE_ZONE("vegetation.start", "vegetation");
    const std::int64_t began = platform::monotonic_ns();
    for (;;) {
        if (slice_ns > 0 && !impl_->rnd.device().takes_work()) return false;
        switch (step(error)) {
            case Step::Done: return true;
            case Step::Failed: return false;
            case Step::Waits:
                if (slice_ns > 0) return false;
                jobs::wait(impl_->laid_out);
                break;
            case Step::Made: break;
        }
        if (slice_ns > 0 && platform::monotonic_ns() - began >= slice_ns) return false;
    }
}

bool TableStart::laid_out() const noexcept { return impl_->laid_out.done(); }
TableBake TableStart::take() noexcept {
    impl_->taken = true;
    return std::move(impl_->bake);
}

namespace {
// How far a front lays the plants of each cover out of their block, along the wind and against it, sideways on their arcs
struct FrontReach { float along = 0, against = 0; };
std::vector<FrontReach> front_reach(const Table& table, const rn::FrameOverride& f) {
    const float open = open_most(f.gust_ground);
    const auto side = [](float height, float angle) { return angle > 1e-3f ? height * (1.0f - std::cos(angle)) / angle : 0.0f; };
    std::vector<FrontReach> out(table.covers.size());
    for (std::size_t c = 0; c < out.size(); ++c)
        for (std::uint32_t i = 0; i < table.covers[c].count && i < kCoverPlants; ++i) {
            if (table.covers[c].plant[i] >= table.source.plants.size()) continue;
            const VegetationPlant& p = table.source.plants[table.covers[c].plant[i]];
            const FrontBend b = front_bend(p, table.source.gust_share, f.gusts, open);
            out[c] = {std::max(out[c].along, side(p.max_height, b.angle)), std::max(out[c].against, side(p.max_height, b.back))};
        }
    return out;
}

// A block of a slot: its global place, its box relative to the render origin, its distance from the eye on the ground plane
struct BlockBox { std::int64_t gz = 0, gx = 0; std::uint32_t slot = 0, block = 0; schema::Vec3 lo{}, hi{}; float d = 0; bool frustum = false, casts = false; };
bool global_order(const BlockBox& a, const BlockBox& b) { return a.gz != b.gz ? a.gz < b.gz : a.gx < b.gx; }
// The draws of one list: per class and geometry page its keys (key order), its first record within the list
struct PlanDraw { std::uint32_t class_row = 0, first = 0, keys_at = 0, keys = 0; };
struct Origin { double x = 0, y = 0, z = 0; };
std::vector<std::uint32_t> record_words(std::span<const rhi::DrawCountRecord> records, std::span<const rhi::DrawCountRange> ranges) {
    std::vector<std::uint32_t> w((records.size_bytes() + ranges.size_bytes()) / 4, 0);
    if (!records.empty()) std::memcpy(w.data(), records.data(), records.size_bytes());
    if (!ranges.empty()) std::memcpy(w.data() + records.size_bytes() / 4, ranges.data(), ranges.size_bytes());
    return w;
}
}  // namespace

struct VegetationRenderer::Impl final : rn::VegetationSource {
    rn::Renderer& rnd;
    terrain::TerrainRenderer& tiles;
    scene::WorldGrid grid;
    Table table;
    TableBake bake;
    TableBuffer table_words;
    terrain::TerrainGround ground;
    std::uint32_t quads = 0, shift = 0;
    Resident resident;
    struct SlotState { std::uint64_t generation = ~0ull; std::uint32_t terrain = kNone, edits = 0; bool grown = false; std::vector<std::uint16_t> lo, hi; std::vector<std::uint64_t> ground; std::vector<std::uint8_t> casts; std::vector<std::array<std::uint64_t, 4>> covers; };
    bool drawn = true, casters = true, warned = false, refused = false;
    float tallest = 0, deepest = 0;
    RenderStats stats;
    Lists camera;
    struct Switches {
        std::vector<std::array<float, kMaxLevels - 1>> at;       // metres for the greatest height, infinity: no such level is there
        std::vector<std::array<bool, kMaxLevels - 1>> settled;   // it stands between two switches in metres, for every height
    };
    Switches camera_switches;
    float camera_reach = 1;
    std::vector<std::uint32_t> cpu_draw_words;
    // the casters of the camera collected last
    std::vector<CasterSite> caster_sites;
    std::vector<CasterList> caster_lists;
    CullFrame caster_frame;
    std::vector<PlantFrame> full_plants;
    std::uint64_t camera_cost = 0;
    unsigned error_step = 0;
    GridEye caster_screen{};
    bool budget_enabled = false;
    [[nodiscard]] std::uint64_t camera_triangles() const noexcept override { return camera_cost; }
    [[nodiscard]] std::uint32_t key_triangles(std::uint32_t key) const;
    void price_plants(const rn::ProceduralView& v, CullFrame& frame, std::span<const BlockBox> cam, bool gpu);
    Origin caster_origin;
    terrain::TerrainRenderer::GroundRelief relief;  // the drawn ground of the view being collected
    std::vector<PlanDraw> plan;
    std::vector<std::size_t> level_counts;
    bool levels_in = false;  // every key's level is in the store
    std::size_t left_out_seen = 0;  // of the renderer's left out graphs
    std::vector<std::uint32_t> plan_keys;
    // the GPU stage
    StageMode mode = StageMode::Auto;
    std::uint64_t budget = 8ull << 20;
    gpu::Kernels kernels;
    struct GpuSlot { std::uint64_t generation = ~0ull; std::uint32_t terrain = kNone; std::vector<std::uint32_t> arena; std::vector<std::uint8_t> grown, pending, moved; };
    std::uint32_t capacity = 0;
    bool filter_blocks = true;
    struct Late { rhi::BufferHandle buffer; std::uint64_t frame = 0, serial = 0; bool pending = false; rhi::LateReadback read; };
    struct View {
        rhi::BufferHandle classes, records, work;
        std::uint32_t class_words = 0, record_words = 0, work_words = 0, head_words = 0;
        std::vector<std::uint32_t> head;
        std::uint64_t last = 0;
        bool fresh = true;
        std::vector<Late> late;
        std::uint64_t instances = 0, triangles = 0, skipped = 0, read_serial = 0, serial = 0;
        std::uint32_t tested = 0, hidden = 0;
        rn::VegetationFeedback feedback;
        std::vector<std::uint64_t> class_instances, key_instances;
        void release(rhi::Device& dev) {
            for (rhi::BufferHandle* b : {&classes, &records, &work}) if (b->valid()) { dev.destroy(*b); *b = {}; }
            for (Late& l : late) if (l.buffer.valid()) dev.destroy(l.buffer);
            late.clear();
            head.clear();
        }
    };
    struct Window {
        std::uint64_t entity = 0;
        std::uint32_t seen = 0;
        CpuStage stage;
        Casters shade;
        std::array<SlotState, kSlots> slots{};
        rn::TriangleDemand prices;
        std::uint64_t price_revision = 0, price_stamp = 0;
        bool priced = false, last_gpu = false;
        std::array<GpuSlot, kSlots> gslots{};
        rhi::BufferHandle cells_buffer, arena_buffer;
        std::vector<std::uint32_t> free_arena;
        View view;

        rhi::Device& device;
        explicit Window(Impl& m) : device(m.rnd.device()) {
            stage.reset(m.table, m.quads, m.shift, m.ground.remap);
            shade.reset(m.rnd, m.table, m.bake, m.ground.quantum, m.ground.spacing, m.slope(), m.quads);
        }
        Window(const Window&) = delete;
        Window& operator=(const Window&) = delete;
        ~Window() {
            for (const auto b : {cells_buffer, arena_buffer}) if (b.valid()) device.destroy(b);
            view.release(device);
        }
    };
    std::vector<std::unique_ptr<Window>> windows;
    Window* window = nullptr;
    std::uint32_t windows_frame = 0;
    void select_window(const rn::ProceduralView& v);
    View face_view;       // the reflection probes' faces, one after the other; made with the first one
    bool growing = true;  // blocks in the camera's reach wait to be grown, or no camera drew yet
    struct Pending {
        bool active = false, dispatch = false;
        View* view = nullptr;
        rhi::BufferHandle cells_staging, head_staging, grow, lean;
        std::vector<BlockBox> camera;
        std::vector<std::array<std::uint64_t, 3>> cell_copies;  // staging byte, cells byte, bytes
        std::uint64_t head_bytes = 0;
        std::uint32_t grow_groups = 0, groups = 0;
    } pending;
    rhi::OffFrameBuild kernels_build;  // last: destroyed first, before `kernels` it fills

    Impl(rn::Renderer& r_, terrain::TerrainRenderer& n, const scene::WorldGrid& g, Table t) : rnd(r_), tiles(n), grid(g), table(std::move(t)) {}
    ~Impl() override {
        kernels_build.reset();
        if (rnd.vegetation_source() == this) rnd.set_vegetation_source(nullptr);
        face_view.release(rnd.device());
        drop_bake(rnd, bake);
    }

    [[nodiscard]] float slope() const noexcept { return static_cast<float>(ground.spacing > 0 ? std::ldexp(1.0, static_cast<int>(shift)) * ground.quantum / ground.spacing : 0.0); }  // a slope byte's step
    void make_plan();
    void take_levels();  // the plants' levels added since the bake, into its keys and the plan
    void update_meta(std::uint32_t s, const terrain::RenderTile& tile, std::span<const std::uint32_t> pages);
    [[nodiscard]] std::uint64_t ground_of(const terrain::RenderTile& tile, std::uint32_t block) const;  // the codes and quads a block grew on, hashed
    [[nodiscard]] bool take_gpu(StageMode want);
    void reset_slots();
    [[nodiscard]] std::vector<std::uint32_t> head_words(const CullFrame& frame, const Origin& origin, std::uint32_t list_records) const;
    [[nodiscard]] rhi::DrawCountRecord key_record(std::uint32_t key, std::uint32_t base, std::uint32_t count) const;
    // the plan's draws of a list; `lists` (one the CPU made) places kept-first records, else the GPU writes them and every draw goes out
    bool read_lists(StageLists& out, std::string& error);
    bool describe_view(rn::ViewWork& work, std::string& error) override;
    void plan_draws(const Lists* lists, rhi::BufferHandle buffer, std::uint32_t list_word, std::uint32_t words, const schema::Vec3& lo, const schema::Vec3& hi,
                    std::vector<rhi::DrawCountRecord>* records, std::vector<rhi::DrawCountRange>* ranges, std::vector<rn::VegetationDraw>& out) const;
    [[nodiscard]] std::uint64_t ranges_at() const noexcept { return static_cast<std::uint64_t>(table.keys) * sizeof(rhi::DrawCountRecord); }
    [[nodiscard]] std::uint64_t record_bytes(std::size_t draws) const noexcept { return ranges_at() + static_cast<std::uint64_t>(draws) * sizeof(rhi::DrawCountRange); }  // the camera list's records, then the ranges of a plan of `draws`
    void gpu_ring(std::vector<BlockBox>& all, float greatest, std::vector<std::uint32_t>& grow_list);
    void gpu_frame(rn::Renderer& r, const rn::ProceduralView& v, const CullFrame& frame, const Origin& origin, const std::vector<BlockBox>& cam, const std::vector<std::uint32_t>& grow_list,
                   const schema::Vec3& lo, const schema::Vec3& hi, std::vector<rn::VegetationDraw>& camera_draws);
    void settle_view(View& v, bool all);
    void collect(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::VegetationDraw>& out) override;
    void collect_camera(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::VegetationDraw>& out);
    void collect_face(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::VegetationDraw>& out);
    [[nodiscard]] FrameInputs frame_inputs(const rn::ProceduralView& v, const Origin& origin) const;
    // per plant the distances its levels switch at; `share`: the screen heights a plant has to fill for a level, over the ones the level names
    [[nodiscard]] Switches level_switches(float tan_half, float share) const;
    [[nodiscard]] std::vector<BlockBox> block_boxes(const rn::ProceduralView& v, const Origin& origin) const;  // every block of a grown slot
    void draw_blocks(rn::Renderer& r, const rn::ProceduralView& v, const CullFrame& frame, const Origin& origin, const std::vector<BlockBox>& all, const std::vector<std::uint32_t>& grow_list,
                     float greatest, float cast_reach, bool gpu, std::vector<rn::VegetationDraw>& out);
    [[nodiscard]] bool grows() const noexcept override { return growing; }
    void grow_site(const CasterSite& site, std::vector<Record>& out) const;
    void collect_casters(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::local_shadows::Box>& boxes) override;
    void sun_level(const rn::ShadowView& level, rn::VegetationLevel& out) override { window->shade.level(level, out); }
    void collect_shadows(rn::Renderer& r, std::span<const rn::ProceduralShadowView> casts, std::vector<std::vector<rn::VegetationDraw>>& out) override;
    [[nodiscard]] bool gusty() const { return rnd.frame_override().wind && rnd.frame_override().gusts.active; }
    [[nodiscard]] bool sways(const rn::Renderer& r) const noexcept override {
        if (stats.blocks == 0 || r.scene_wind().speed <= 0.0f) return false;
        for (std::size_t p = 0; p < table.source.plants.size(); ++p) if (table.source.plants[p].wind > 0.0f) return true;
        return false;
    }
    [[nodiscard]] rn::VegetationFeedback feedback() const noexcept override {
        if (!stats.gpu || !stats.blocks) return {};
        auto f = window->view.feedback;
        f.active = filter_blocks;
        return f;
    }
    void record(rn::Renderer& r, rendergraph::Graph& graph) override { record_camera(r, graph, {}, false); }
    void record_camera(rn::Renderer& r, rendergraph::Graph& graph, rn::VegetationOcclusion depth, bool full_first) override;
    rhi::BufferHandle pass_words(View& view, const std::vector<BlockBox>& cam, bool test);
    void name_left_out();
    void settle(rn::Renderer&) override {
        name_left_out();
        for (auto& w : windows) if (w) settle_view(w->view, true);
        if (stats.gpu) publish(window->view, true);
    }
    void publish(const View& v, bool finished = false) {
        stats.instances = stats.blocks != 0 ? v.instances : 0;
        if (!budget_enabled || finished) camera_cost = stats.blocks != 0 ? v.triangles : 0;
        stats.occlusion_tested_blocks = stats.blocks ? v.tested : 0;
        stats.occluded_blocks = stats.blocks ? v.hidden : 0;
        stats.occluded_instances = stats.blocks ? v.skipped : 0;
        stats.class_instances = v.class_instances;
        stats.key_instances = v.key_instances;
        if (stats.blocks == 0) for (auto* counts : {&stats.class_instances, &stats.key_instances}) std::fill(counts->begin(), counts->end(), 0);
    }
};

void VegetationRenderer::Impl::name_left_out() {
    const std::vector<std::string>& graphs = rnd.left_out_graphs();
    if (left_out_seen > graphs.size()) left_out_seen = 0;  // the renderer began anew
    for (; left_out_seen < graphs.size(); ++left_out_seen) {
        const std::string& shader = graphs[left_out_seen];
        const rn::MaterialStore::GraphShader* graph = rnd.materials().graph_shader(shader);
        for (std::size_t c = 0; graph != nullptr && c < bake.classes.size(); ++c)
            if (rnd.materials().shader_of(bake.classes[c].material) == shader)
                core::emit(core::Severity::Warning, "vegetation", "vegetation " + class_name(c) + " is not drawn where its graph " + graph->label + " did not compile; the renderer's error names the form and the fault");
    }
}

void VegetationRenderer::Impl::take_levels() {
    if (levels_in) return;
    bool all = true, moved = false;
    for (std::uint32_t i = 0; i < bake.keys.size(); ++i) {
        auto& k = bake.keys[i];
        const auto& plant = table.plants[k.plant];
        const auto handle = resident_plant_mesh(rnd, table, plant, i - plant.first_key, all);
        const auto* m = rnd.meshes().mesh(handle);
        if (!m || m->lods.empty() || m->layout != bake.classes[k.class_row].layout) { all = false; continue; }
        const auto wanted = table.key_meshes[i].level;
        const auto slot = m->resident_slot(wanted);
        if (wanted != slot || m->partial) all = false;
        moved = moved || k.mesh != handle || k.level != slot || k.page != m->lods[slot].page || level_counts[i] != m->lods.size();
        k.mesh = handle;
        k.level = slot;
        k.page = m->lods[slot].page;
    }
    if (moved) {
        make_plan();
        for (auto& w : windows) if (w) { ++w->price_revision; w->view.fresh = true; }
    }
    levels_in = all;
}

void VegetationRenderer::Impl::make_plan() {
    ++stats.plan_builds;
    level_counts.resize(bake.keys.size());
    for (std::size_t i = 0; i < bake.keys.size(); ++i) {
        const auto* mesh = rnd.meshes().mesh(bake.keys[i].mesh);
        level_counts[i] = mesh ? mesh->lods.size() : 0;
    }
    plan.clear();
    plan_keys.clear();
    for (std::size_t c = 0; c < bake.classes.size(); ++c) {
        // the class's keys grouped by their geometry page; a key outside the pool is a page of its own
        std::vector<std::pair<std::uint64_t, std::uint32_t>> keys;
        for (std::uint32_t k = 0; k < bake.keys.size(); ++k)
            if (bake.keys[k].class_row == c) keys.emplace_back(bake.keys[k].page != kNone ? bake.keys[k].page : (1ull << 32) | k, k);
        std::stable_sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (std::size_t i = 0; i < keys.size();) {
            std::size_t j = i + 1;
            while (j < keys.size() && keys[j].first == keys[i].first) ++j;
            PlanDraw d;
            d.class_row = static_cast<std::uint32_t>(c);
            d.first = static_cast<std::uint32_t>(plan_keys.size());
            d.keys_at = d.first;
            d.keys = static_cast<std::uint32_t>(j - i);
            for (std::size_t m = i; m < j; ++m) plan_keys.push_back(keys[m].second);
            plan.push_back(d);
            i = j;
        }
    }
}

std::uint64_t VegetationRenderer::Impl::ground_of(const terrain::RenderTile& tile, std::uint32_t block) const {
    const std::uint32_t per = blocks_per_axis(quads), x0 = (block % per) * kBlockSide, z0 = (block / per) * kBlockSide;
    std::uint64_t h = 14695981039346656037ull;
    for (std::uint32_t z = z0; z <= std::min(z0 + kBlockSide, quads); ++z)
        for (std::uint32_t x = x0; x <= std::min(x0 + kBlockSide, quads); ++x) h = (h ^ tile.code(static_cast<int>(x), static_cast<int>(z))) * 1099511628211ull;
    for (std::uint32_t z = z0; z < std::min(z0 + kBlockSide, quads); ++z)
        for (std::uint32_t x = x0; x < std::min(x0 + kBlockSide, quads); ++x) h = (h ^ (0x10000u | tile.quad(static_cast<int>(x), static_cast<int>(z)))) * 1099511628211ull;
    return h;
}

void VegetationRenderer::Impl::update_meta(std::uint32_t s, const terrain::RenderTile& tile, std::span<const std::uint32_t> pages) {
    ++window->price_revision;
    SlotState& st = window->slots[s];
    const Slot& sl = resident.slot(s);
    const std::uint32_t per = blocks_per_axis(quads), blocks = per * per;
    st.lo.resize(blocks, 0);
    st.hi.resize(blocks, 0);
    st.casts.resize(blocks, 0);
    st.covers.resize(blocks);
    st.ground.resize(blocks, 0);
    for (const std::uint32_t b : pages) {
        if (b >= blocks) continue;
        const std::uint32_t x0 = (b % per) * kBlockSide, z0 = (b / per) * kBlockSide;
        std::uint16_t lo = 0xFFFF, hi = 0;
        for (std::uint32_t z = z0; z <= std::min(z0 + kBlockSide, quads); ++z)
            for (std::uint32_t x = x0; x <= std::min(x0 + kBlockSide, quads); ++x) {
                const std::uint16_t c = tile.code(static_cast<int>(x), static_cast<int>(z));
                lo = std::min(lo, c);
                hi = std::max(hi, c);
            }
        st.ground[b] = ground_of(tile, b);
        st.lo[b] = lo;
        st.hi[b] = hi;
        window->shade.touch(s, b);
        // the covers that grow here; one that holds a caster plant makes it a caster block
        std::uint8_t casts = 0;
        std::array<std::uint64_t, 4> covers{};
        for (std::uint32_t i = 0; i < kBlockCells && static_cast<std::size_t>(b) * kBlockCells + i < sl.cells.size(); ++i) {
            const Cell c = cell_of(sl.cells[static_cast<std::size_t>(b) * kBlockCells + i]);
            if (c.type == 0 || c.type > window->shade.covers().size() || c.density == 0 || c.growth == 0) continue;
            covers[(c.type - 1u) / 64u] |= 1ull << ((c.type - 1u) % 64u);
            casts |= window->shade.covers()[c.type - 1];
        }
        st.casts[b] = casts;
        st.covers[b] = covers;
    }
}

bool VegetationRenderer::Impl::take_gpu(StageMode want) {
    if (want == StageMode::Cpu || table.max_places == 0) return false;
    rhi::Device& dev = rnd.device();
    if (!gpu::capable(dev.capabilities())) {
        if (want == StageMode::Gpu && !refused) core::emit(core::Severity::Info, "vegetation", "vegetation.stage gpu: the device's compute writes no buffers that draws read; the CPU stage grows and culls");
        refused = true;
        return false;
    }
    if (!kernels_build.done()) {
        if (!kernels_build.ready(dev, [this] {
            std::string error;
            if (!gpu::build(rnd.device(), kernels, error)) core::emit(core::Severity::Error, "vegetation", "vegetation GPU stage: " + error + "; the CPU stage grows and culls");
        })) return false;
    }
    if (!kernels.ready) return false;
    if (!window->arena_buffer.valid()) {
        // every block whose box lies within the greatest reach of an eye anywhere in its chunk, chunk edges included
        const double block_m = kBlockSide * ground.spacing;
        const double across = block_m > 0 ? std::ceil(2.0 * static_cast<double>(table.greatest_reach) / block_m) + 3.0 : 1.0;
        capacity = static_cast<std::uint32_t>(std::min<double>(across * across, static_cast<double>(kSlots) * resident.pages()));
        window->free_arena.resize(capacity);
        for (std::uint32_t i = 0; i < capacity; ++i) window->free_arena[i] = capacity - 1 - i;
        rhi::BufferDesc bd;
        bd.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(kSlots) * resident.pages() * kPageBytes, 256);
        bd.usage = rhi::BufferUsage::Storage | rhi::BufferUsage::CopyDest;
        bd.name = "vegetation-cells";
        window->cells_buffer = dev.create_buffer(bd);
        bd.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(capacity) * kBlockCells * table.max_places * sizeof(Record), 256);
        bd.usage = rhi::BufferUsage::Storage;
        bd.name = "vegetation-arena";
        window->arena_buffer = dev.create_buffer(bd);
        if (!window->cells_buffer.valid() || !window->arena_buffer.valid()) { core::emit(core::Severity::Error, "vegetation", "vegetation GPU stage: its cells or arena were not made; the CPU stage grows and culls"); kernels.ready = false; return false; }
    }
    return true;
}

void VegetationRenderer::Impl::reset_slots() {
    for (SlotState& st : window->slots) st.grown = false;
    for (GpuSlot& g : window->gslots) {
        for (const std::uint32_t a : g.arena) if (a != kNone) window->free_arena.push_back(a);
        g = GpuSlot{};
    }
    window->view.fresh = true;
}

std::vector<std::uint32_t> VegetationRenderer::Impl::head_words(const CullFrame& frame, const Origin& origin, std::uint32_t list_records) const {
    // head, table, frame, slots, layer means, class rows; then the list at w[14], `list_records` records of it where the GPU writes them, and
    // while gust fronts pass the GPU stage's bend of its first w[17] records behind it, at w[16]
    std::vector<std::uint32_t> w(kHeadWords, 0);
    w[0] = static_cast<std::uint32_t>(w.size());
    w.insert(w.end(), table_words.words.begin(), table_words.words.end());
    w[1] = static_cast<std::uint32_t>(w.size());
    const std::vector<std::uint32_t> fw = frame_words(frame);
    w.insert(w.end(), fw.begin(), fw.end());
    w[3] = static_cast<std::uint32_t>(w.size());
    const double side = grid.cell;
    for (std::uint32_t s = 0; s < kSlots; ++s) {
        const Slot& sl = resident.slot(s);
        w.push_back(fbits(static_cast<float>(grid.origin_x + sl.x * side - origin.x)));
        w.push_back(fbits(static_cast<float>(grid.origin_z + sl.z * side - origin.z)));
    }
    // the drawn ground's relief: always there, so a view's buffer holds it when it comes in (manual 42, "Relief")
    if (!relief.words.empty()) w[w[1] + kFrameReliefWord] = static_cast<std::uint32_t>(w.size());
    w.insert(w.end(), relief.words.begin(), relief.words.end());
    w.resize(w.size() + kReliefHeadWords - relief.words.size(), 0);
    for (std::uint32_t s = 0; s < kSlots; ++s) for (const std::int32_t c : {resident.slot(s).x, resident.slot(s).z}) w.push_back(relief.words.empty() ? 0u : static_cast<std::uint32_t>(c));
    w[2] = static_cast<std::uint32_t>(w.size());
    for (const std::array<float, 3>& m : ground.means) { w.push_back(fbits(m[0])); w.push_back(fbits(m[1])); w.push_back(fbits(m[2])); w.push_back(0); }
    w[12] = static_cast<std::uint32_t>(w.size());
    for (const ClassBake& cb : bake.classes) { w.push_back(cb.surface ? 1u : 0u); w.push_back(cb.contact ? 1u : 0u); w.push_back(0); w.push_back(0); }
    w[4] = fbits(table.source.wavelength);
    w[5] = fbits(table.source.gust_share);
    w[6] = fbits(static_cast<float>(ground.quantum));
    w[7] = fbits(static_cast<float>(ground.base - origin.y));
    w[8] = fbits(static_cast<float>(ground.spacing));
    w[9] = fbits(slope());
    w[10] = static_cast<std::uint32_t>(ground.means.size());
    w[11] = static_cast<std::uint32_t>(table.plants.size());
    w[13] = static_cast<std::uint32_t>(bake.classes.size());
    while (w.size() % 4 != 0) w.push_back(0);
    w[14] = static_cast<std::uint32_t>(w.size());
    w[15] = w[14] + list_records * 4;
    if (list_records != 0 && gusty()) { w[16] = w[15]; w[17] = std::min(list_records, gpu::kLeanMost); w[15] += w[17]; }
    return w;
}

rhi::DrawCountRecord VegetationRenderer::Impl::key_record(std::uint32_t key, std::uint32_t base, std::uint32_t count) const {
    rhi::DrawCountRecord rec;
    rec.base = base;
    rec.instances = count;
    rec.first_instance = base;
    const KeyBake& kb = bake.keys[key];
    const rn::GpuMesh* mesh = rnd.meshes().mesh(kb.mesh);
    if (mesh == nullptr || kb.level >= mesh->lods.size()) { rec.instances = 0; return rec; }
    const rn::GpuLod& lod = mesh->lods[kb.level];
    const bool pooled = lod.page != kNone;
    rec.indices = lod.index_count;
    rec.first_index = pooled ? static_cast<std::uint32_t>(lod.index_offset / lod.index_stride()) : 0u;
    rec.base_vertex = pooled ? static_cast<std::int32_t>(lod.vertex_offset / sizeof(rn::GpuVertex)) : 0;
    rec.index_buffer = pooled ? lod.page : 0u;
    return rec;
}

void VegetationRenderer::Impl::plan_draws(const Lists* lists, rhi::BufferHandle buffer, std::uint32_t list_word, std::uint32_t words, const schema::Vec3& lo, const schema::Vec3& hi,
                                          std::vector<rhi::DrawCountRecord>* records, std::vector<rhi::DrawCountRange>* ranges, std::vector<rn::VegetationDraw>& out) const {
    for (std::size_t p = 0; p < plan.size(); ++p) {
        const PlanDraw& pd = plan[p];
        rn::VegetationDraw d;
        d.material = bake.classes[pd.class_row].material;
        d.buffer = buffer;
        d.list_word = list_word;
        d.words = words;
        d.first = pd.first;
        d.max_draws = pd.keys;
        d.range_offset = ranges_at() + p * sizeof(rhi::DrawCountRange);
        d.lo = lo;
        d.hi = hi;
        d.counts_known = lists != nullptr;
        std::uint32_t kept = 0, written = 0;
        for (std::uint32_t pass = 0; pass < 2; ++pass)
            for (std::uint32_t i = 0; i < pd.keys; ++i) {
                const std::uint32_t k = plan_keys[pd.keys_at + i];
                const std::uint32_t count = lists != nullptr && k < lists->counts.size() ? lists->counts[k] : 0u, base = lists != nullptr && k < lists->offsets.size() ? lists->offsets[k] : 0u;
                if (pass == 0) {
                    if (i == 0) { d.mesh = bake.keys[k].mesh; d.lod = bake.keys[k].level; }
                    d.keys.push_back(rn::VegetationKey{bake.keys[k].mesh, bake.keys[k].level, base, count, k});
                }
                if (lists == nullptr || (count != 0) != (pass == 0)) continue;
                if (records != nullptr) (*records)[d.first + written] = key_record(k, base, count);
                ++written;
                kept += pass == 0 ? 1u : 0u;
            }
        if (ranges != nullptr) (*ranges)[p] = rhi::DrawCountRange{d.first, kept};
        if (lists == nullptr || kept != 0) out.push_back(std::move(d));
    }
}

// The GPU stage's ring: a block in reach keeps an arena slot; one that leaves frees its slot; a block grows once its pages are on the GPU
void VegetationRenderer::Impl::gpu_ring(std::vector<BlockBox>& all, float greatest, std::vector<std::uint32_t>& grow_list) {
    auto& gslots = window->gslots;
    auto& free_arena = window->free_arena;
    const std::uint32_t pages = resident.pages();
    std::vector<std::uint8_t> in_ring(static_cast<std::size_t>(kSlots) * pages, 0);
    bool any_grown = false;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const BlockBox& b = all[i];
        if (b.d > greatest) continue;
        in_ring[static_cast<std::size_t>(b.slot) * pages + b.block] = 1;
        const GpuSlot& g = gslots[b.slot];
        any_grown = any_grown || (b.block < g.grown.size() && g.grown[b.block] != 0);
    }
    for (std::uint32_t s = 0; s < kSlots; ++s)
        for (std::uint32_t b = 0; b < gslots[s].arena.size(); ++b)
            if (gslots[s].arena[b] != kNone && in_ring[static_cast<std::size_t>(s) * pages + b] == 0) { free_arena.push_back(gslots[s].arena[b]); gslots[s].arena[b] = kNone; gslots[s].grown[b] = 0; }
    // the uploads: changed and new pages within the budget, slots in order
    pending.cell_copies.clear();
    std::uint64_t left = budget;
    std::vector<std::uint32_t> staged;
    for (std::uint32_t s = 0; s < kSlots; ++s) {
        GpuSlot& g = gslots[s];
        const Slot& sl = resident.slot(s);
        for (std::uint32_t p = 0; p < g.pending.size() && left >= kPageBytes; ++p) {
            if (g.pending[p] == 0 || static_cast<std::size_t>(p + 1) * kBlockCells > sl.cells.size()) continue;
            const std::uint64_t src = staged.size() * 4ull, dst = (static_cast<std::uint64_t>(s) * pages + p) * kPageBytes;
            const auto at = static_cast<std::ptrdiff_t>(static_cast<std::size_t>(p) * kBlockCells);
            staged.insert(staged.end(), sl.cells.begin() + at, sl.cells.begin() + at + std::ptrdiff_t{kBlockCells});
            if (!pending.cell_copies.empty() && pending.cell_copies.back()[0] + pending.cell_copies.back()[2] == src && pending.cell_copies.back()[1] + pending.cell_copies.back()[2] == dst) pending.cell_copies.back()[2] += kPageBytes;
            else pending.cell_copies.push_back({src, dst, kPageBytes});
            g.pending[p] = 0;
            left -= kPageBytes;
            ++stats.frame_pages;
        }
    }
    stats.frame_bytes = static_cast<std::uint64_t>(stats.frame_pages) * kPageBytes;
    stats.pages_uploaded += stats.frame_pages;
    stats.bytes_uploaded += stats.frame_bytes;
    if (!staged.empty()) pending.cells_staging = rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(staged.data()), staged.size() * 4), rhi::BufferUsage::CopySource, "vegetation-cells-upload");
    // the blocks to grow: in reach with an arena slot, not grown, their page on the GPU; nearest first, 8 a frame, all of them at a spawn
    std::vector<std::size_t> want;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const BlockBox& b = all[i];
        if (b.d > greatest) continue;
        GpuSlot& g = gslots[b.slot];
        if (b.block >= g.arena.size()) continue;
        if (g.arena[b.block] == kNone) {
            if (free_arena.empty()) { if (!warned) core::emit(core::Severity::Warning, "vegetation", "vegetation GPU stage: the arena of " + std::to_string(capacity) + " blocks is full"); warned = true; continue; }
            g.arena[b.block] = free_arena.back();
            free_arena.pop_back();
            g.grown[b.block] = 0;
        }
        if ((g.grown[b.block] == 0 || g.moved[b.block] != 0) && g.pending[b.block] == 0) want.push_back(i);
    }
    std::sort(want.begin(), want.end(), [&](std::size_t a, std::size_t b) { return all[a].d != all[b].d ? all[a].d < all[b].d : global_order(all[a], all[b]); });
    if (any_grown && want.size() > 8) want.resize(8);
    stats.waiting_blocks = 0;
    for (const std::size_t i : want) {
        const BlockBox& b = all[i];
        GpuSlot& g = gslots[b.slot];
        g.grown[b.block] = 1;
        g.moved[b.block] = 0;
        grow_list.insert(grow_list.end(), {g.arena[b.block], b.slot, b.block, static_cast<std::uint32_t>(resident.slot(b.slot).x), static_cast<std::uint32_t>(resident.slot(b.slot).z), g.terrain, 0u, 0u});
    }
    for (const BlockBox& b : all) if (b.d <= greatest && b.block < gslots[b.slot].grown.size() && (gslots[b.slot].grown[b.block] == 0 || gslots[b.slot].moved[b.block] != 0)) ++stats.waiting_blocks;
    stats.frame_grown = static_cast<std::uint32_t>(want.size());
    stats.grown_blocks += want.size();
}

void VegetationRenderer::Impl::settle_view(View& v, bool all) {
    rhi::Device& dev = rnd.device();
    const std::uint32_t keys = table.keys;
    for (Late& l : v.late) {
        // asked once its frame is past, read once the device answered
        if (!l.pending || (!all && dev.frame_index() <= l.frame)) continue;
        l.read.ask(dev, l.buffer);
        if ((!all && dev.frame_index() < l.frame + dev.frames_in_flight()) || !l.read.ready(dev)) continue;
        l.pending = false;
        l.read.clear();
        if (l.serial <= v.read_serial) continue;
        const auto* w = static_cast<const std::uint32_t*>(dev.map(l.buffer));
        if (w == nullptr) continue;
        v.class_instances.assign(bake.classes.size(), 0);
        v.key_instances.assign(keys, 0);
        v.read_serial = l.serial;
        v.tested = w[0];
        v.hidden = w[1];
        v.feedback = {};
        if (v.tested) v.feedback.probe = l.serial;
        v.instances = v.skipped = v.triangles = 0;
        for (std::uint32_t k = 0; k < keys; ++k) {
            const std::uint64_t n = w[2 + keys + k * 2], skipped = w[2 + k];
            const std::uint64_t triangles = key_record(k, 0, 0).indices / 3;
            v.skipped += skipped;
            v.feedback.triangles += (n + skipped) * triangles;
            v.feedback.hidden += skipped * triangles;
            v.instances += n;
            v.triangles += n * key_triangles(k);
            v.key_instances[k] = n;
            if (bake.keys[k].class_row < v.class_instances.size()) v.class_instances[bake.keys[k].class_row] += n;
        }
        dev.unmap(l.buffer);
    }
}

void VegetationRenderer::Impl::select_window(const rn::ProceduralView& v) {
    if (windows_frame != v.frame) {
        windows_frame = v.frame;
        for (std::size_t i = 1; i < windows.size(); ++i) {
            if (!windows[i] || v.frame - windows[i]->seen <= 1) continue;
            windows[i].reset();
            resident.release_window(i);
        }
    }
    // A mirror carries the screen camera's entity. Ring zero always belongs to the screen.
    std::size_t index = 0;
    const bool replay = v.settings.reference_offset && windows[0]->seen == v.frame && windows[0]->entity == v.camera.entity;
    if (!v.primary && !replay) {
        index = windows.size();
        for (std::size_t i = 1; i < windows.size(); ++i) {
            const auto& w = windows[i];
            if (w && w->entity == v.camera.entity && w->seen != v.frame) { index = i; break; }
            if (!w && index == windows.size()) index = i;
        }
        if (index == windows.size()) windows.emplace_back();
        if (!windows[index]) windows[index] = std::make_unique<Window>(*this);
    }
    window = windows[index].get();
    window->entity = v.camera.entity;
    window->seen = v.frame;
    resident.select_window(index);
}

void VegetationRenderer::Impl::collect(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::VegetationDraw>& out) {
    JAGE_PROFILE_ZONE("vegetation.collect", "vegetation");
    camera_cost = 0;
    error_step = 0;
    full_plants.clear();
    budget_enabled = v.settings.triangle_budget != 0;
    caster_sites.clear();
    caster_lists.clear();
    pending = Pending{};
    if (!v.capture) {
        select_window(v);
        collect_camera(r, v, out);
        // the lists of the CPU stage leave out a class that is wholly out of view
        for (const auto& plants : bake.classes) r.world_holds(plants.material, plants.layout);
        return;
    }
    // the statistics are the cameras'
    RenderStats kept = std::exchange(stats, RenderStats{});
    collect_face(r, v, out);
    kept.plan_builds += stats.plan_builds;
    stats = std::move(kept);
}

FrameInputs VegetationRenderer::Impl::frame_inputs(const rn::ProceduralView& v, const Origin& origin) const {
    const schema::Vec3 eye = v.camera.world.transform_point({0, 0, 0});
    FrameInputs in;
    in.eye_x = static_cast<double>(eye.x) + origin.x; in.eye_z = static_cast<double>(eye.z) + origin.z;
    in.origin_x = grid.origin_x; in.origin_z = grid.origin_z; in.chunk_side = grid.cell;
    in.reach_scale = std::clamp(v.settings.vegetation_reach, 0.25f, 1.0f); in.density = std::clamp(v.settings.vegetation_density, 0.0f, 1.0f);
    return in;
}

VegetationRenderer::Impl::Switches VegetationRenderer::Impl::level_switches(float tan_half, float share) const {
    Switches out{std::vector<std::array<float, kMaxLevels - 1>>(table.plants.size()), std::vector<std::array<bool, kMaxLevels - 1>>(table.plants.size())};
    std::vector<std::array<float, kMaxLevels - 1>>& switches = out.at;
    for (std::size_t p = 0; p < table.plants.size(); ++p) {
        const VegetationPlant& vp = table.source.plants[p];
        for (std::uint32_t l = 0; l + 1 < kMaxLevels; ++l) {
            float at = std::numeric_limits<float>::infinity();
            const std::uint32_t k = table.plants[p].first_key + l;
            if (l + 1 < table.plants[p].levels && k < bake.keys.size()) {
                const rn::GpuMesh* m = rnd.meshes().mesh(bake.keys[k].mesh);
                float fraction = m != nullptr && l + 1 < m->lods.size() ? m->lods[l + 1].screen_fraction : 0.0f;
                if (table.plants[p].own) fraction = m != nullptr && !m->lods.empty() ? std::sqrt(static_cast<float>(m->lods[0].index_count / 3) * kTrianglePixels / kPlantFill) / 1080.0f : 0.0f;
                if (fraction > 1e-3f && tan_half > 0) at = vp.max_height * share / (2.0f * tan_half * fraction);
            }
            if (table.plants[p].own && l + 1 < table.plants[p].levels) {
                if (vp.own_levels[l].from > 0) at = vp.own_levels[l].from;
                else {
                    const float last = l == 0 ? 0 : switches[p][l - 1];
                    std::uint32_t next = l + 1;
                    while (next + 1 < table.plants[p].levels && vp.own_levels[next].from == 0) ++next;
                    const float end = next + 1 < table.plants[p].levels ? vp.own_levels[next].from : vp.reach;
                    if (last < end && (at <= last || (at >= end && end < vp.reach))) {
                        at = last + (end - last) / static_cast<float>(next - l + 1);
                        out.settled[p][l] = true;
                    }
                }
            }
            switches[p][l] = at;
        }
    }
    return out;
}

std::vector<BlockBox> VegetationRenderer::Impl::block_boxes(const rn::ProceduralView& v, const Origin& origin) const {
    const schema::Vec3 eye = v.camera.world.transform_point({0, 0, 0});
    const double side = grid.cell;
    std::vector<BlockBox> all;
    {
        JAGE_PROFILE_ZONE("vegetation.cull-camera", "vegetation");
        const rn::Frustum frustum = rn::Frustum::from(v.cull_projection * v.view);
        const std::uint32_t per = blocks_per_axis(quads);
        const std::vector<FrontReach> laid = gusty() ? front_reach(table, rnd.frame_override()) : std::vector<FrontReach>{};
        const rn::SceneWind air = rnd.scene_wind();
        const float with_x = air.speed > 0 ? air.velocity[0] / air.speed : 0.0f, with_z = air.speed > 0 ? air.velocity[2] / air.speed : 0.0f;
        for (std::uint32_t s = 0; s < kSlots; ++s) {
            const Slot& sl = resident.slot(s);
            const SlotState& st = window->slots[s];
            if (!sl.used || !st.grown) continue;
            // before the camera's turn a slot may hold another chunk, or its tile may have left
            if (v.capture && (st.generation != sl.generation || tiles.tile(static_cast<std::uint32_t>(sl.x), static_cast<std::uint32_t>(sl.z)) == nullptr ||
                              tiles.slot_of(static_cast<std::uint32_t>(sl.x), static_cast<std::uint32_t>(sl.z)) != st.terrain)) continue;
            const double ox = grid.origin_x + sl.x * side - origin.x, oz = grid.origin_z + sl.z * side - origin.z;
            for (std::uint32_t b = 0; b < per * per && b < st.lo.size(); ++b) {
                const std::uint32_t bx = b % per, bz = b / per;
                const std::uint32_t wq = std::min(kBlockSide, quads - bx * kBlockSide), hq = std::min(kBlockSide, quads - bz * kBlockSide);
                BlockBox k;
                k.slot = s;
                k.block = b;
                k.gx = static_cast<std::int64_t>(sl.x) * per + bx;
                k.gz = static_cast<std::int64_t>(sl.z) * per + bz;
                k.lo = {static_cast<float>(ox + bx * kBlockSide * ground.spacing), static_cast<float>(ground.base + st.lo[b] * ground.quantum - origin.y) - deepest - relief.reach, static_cast<float>(oz + bz * kBlockSide * ground.spacing)};
                k.hi = {static_cast<float>(ox + (bx * kBlockSide + wq) * ground.spacing), static_cast<float>(ground.base + st.hi[b] * ground.quantum - origin.y) + tallest + relief.reach, static_cast<float>(oz + (bz * kBlockSide + hq) * ground.spacing)};
                const float dx = std::max({k.lo.x - eye.x, 0.0f, eye.x - k.hi.x}), dz = std::max({k.lo.z - eye.z, 0.0f, eye.z - k.hi.z});
                k.d = std::sqrt(dx * dx + dz * dz);
                if (!laid.empty() && b < st.covers.size()) {
                    FrontReach out_of;
                    for (std::size_t w = 0; w < 4; ++w)
                        for (std::uint64_t bits = st.covers[b][w]; bits != 0; bits &= bits - 1) {
                            const FrontReach& l = laid[std::min(w * 64 + static_cast<std::size_t>(std::countr_zero(bits)), laid.size() - 1)];
                            out_of = {std::max(out_of.along, l.along), std::max(out_of.against, l.against)};
                        }
                    k.lo.x += std::min(with_x * out_of.along, -with_x * out_of.against); k.hi.x += std::max(with_x * out_of.along, -with_x * out_of.against);
                    k.lo.z += std::min(with_z * out_of.along, -with_z * out_of.against); k.hi.z += std::max(with_z * out_of.along, -with_z * out_of.against);
                }
                k.frustum = frustum.intersects_box(k.lo, k.hi);
                k.casts = st.casts.size() > b && st.casts[b] != 0;
                all.push_back(k);
            }
        }
    }
    return all;
}

// A reflection probe's face draws the blocks the cameras have grown and leaves their window, its slots and its uploads as they are:
// each plant in the level a view of 1080 lines shows at as many pixels, none where it is lower than two of the face's.
void VegetationRenderer::Impl::collect_face(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::VegetationDraw>& out) {
    const rn::RenderSettings& rs = v.settings;
    const float tan_half = std::tan(v.camera.camera.fov * 0.5f * 3.14159265f / 180.0f), lines = static_cast<float>(v.height);
    if (!drawn || !rs.vegetation_cells || quads == 0 || table.keys == 0 || bake.classes.empty() || !(tan_half > 0) || (tiles.rendering_layers() & v.camera.camera.layers) == 0) return;
    take_levels();
    stats.class_instances.assign(bake.classes.size(), 0);
    stats.key_instances.assign(bake.keys.size(), 0);
    const core::Vec3d place = r.world_origin_double();  // the grid's cells are the world's
    const Origin origin{place.x, place.y, place.z};
    relief = tiles.ground_relief(v);
    FrameInputs in = frame_inputs(v, origin);
    const Switches switches = level_switches(tan_half, lines / 1080.0f / std::max(rs.mesh_lod_threshold, 1.0f / 1024));
    std::vector<float> limits(table.plants.size());
    float greatest = 0, cast_reach = 0;
    for (std::size_t p = 0; p < limits.size(); ++p) {
        const VegetationPlant& vp = table.source.plants[p];
        limits[p] = vp.max_height * lines / (4.0f * tan_half);
        const float ends = std::min(vp.reach * in.reach_scale, limits[p]);
        greatest = std::max(greatest, ends);
        cast_reach = std::max(cast_reach, std::min(vp.caster_reach * in.reach_scale, ends));
    }
    in.switches = switches.at;
    in.settled = switches.settled;
    in.limits = limits;
    draw_blocks(r, v, cull_frame(table, resident, in), origin, block_boxes(v, origin), {}, greatest, casters && rs.vegetation_shadows && rs.shadows ? cast_reach : -1.0f, window->last_gpu, out);
}

void VegetationRenderer::Impl::collect_camera(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::VegetationDraw>& out) {
    using Clock = std::chrono::steady_clock;
    const auto ms_since = [](Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); };
    const Clock::time_point t0 = Clock::now();
    name_left_out();
    ++stats.frames;
    stats.blocks = stats.caster_blocks = stats.draws = stats.caster_draws = stats.slots = stats.grown_slots = 0;
    stats.occlusion_tested_blocks = stats.occluded_blocks = 0;
    stats.occluded_instances = 0;
    stats.frame_grown = stats.frame_pages = stats.waiting_blocks = 0;
    stats.frame_bytes = 0;
    stats.dispatched = false;
    stats.instances = stats.casters = 0;
    stats.collect_ms = stats.grow_ms = stats.cull_ms = 0;
    stats.class_instances.assign(bake.classes.size(), 0);
    stats.key_instances.assign(bake.keys.size(), 0);
    camera = Lists{};
    growing = false;
    // the quality keys (manual 48, "Quality keys"); set_drawn, set_casters and a set_stage other than Auto stand over them
    const rn::RenderSettings& rs = v.settings;
    if (!drawn || !rs.vegetation_cells || quads == 0 || table.keys == 0 || bake.classes.empty()) return;
    take_levels();
    const bool cast_on = casters && rs.vegetation_shadows && rs.shadows;
    const StageMode want = mode != StageMode::Auto ? mode : rs.vegetation_stage == rn::VegetationStage::Gpu ? StageMode::Gpu : rs.vegetation_stage == rn::VegetationStage::Cpu ? StageMode::Cpu : StageMode::Auto;
    const bool gpu = take_gpu(want);
    if (gpu != window->last_gpu) reset_slots();
    window->last_gpu = gpu;
    stats.gpu = gpu;
    relief = tiles.ground_relief(v);
    const core::Vec3d place = r.world_origin_double();  // the grid's cells are the world's
    const Origin origin{place.x, place.y, place.z};
    FrameInputs in = frame_inputs(v, origin);
    const auto cx = core::saturate_cast<std::int32_t>(std::floor((in.eye_x - grid.origin_x) / grid.cell)), cz = core::saturate_cast<std::int32_t>(std::floor((in.eye_z - grid.origin_z) / grid.cell));
    std::string error;
    if (!resident.centre(cx, cz, error) && !warned) { core::emit(core::Severity::Warning, "vegetation", "vegetation: " + error); warned = true; }
    std::vector<std::uint32_t> pages, moved;
    for (std::uint32_t s = 0; s < kSlots; ++s) {
        const Slot& sl = resident.slot(s);
        SlotState& st = window->slots[s];
        if (!sl.used) { st.grown = false; continue; }
        ++stats.slots;
        const terrain::RenderTile* tile = sl.x >= 0 && sl.z >= 0 ? tiles.tile(static_cast<std::uint32_t>(sl.x), static_cast<std::uint32_t>(sl.z)) : nullptr;
        pages.clear();
        if (tile == nullptr || tile->samples != quads + 1) { st.grown = false; continue; }
        const std::uint32_t tslot = tiles.slot_of(static_cast<std::uint32_t>(sl.x), static_cast<std::uint32_t>(sl.z));
        resident.take_dirty(s, pages);
        const bool fresh = !st.grown || st.generation != sl.generation || st.terrain != tslot;
        if (fresh) {
            pages.resize(resident.pages());
            std::iota(pages.begin(), pages.end(), 0u);
            window->shade.take_slot(s, resident.pages());
        }
        // heights or the surface map changed in place under a grown slot: the blocks whose own codes or quads moved grow again
        moved.clear();
        if (const std::uint32_t edits = tiles.slot_edits(tslot); edits != st.edits) {
            if (!fresh) for (std::uint32_t b = 0; b < st.ground.size(); ++b) if (ground_of(*tile, b) != st.ground[b]) moved.push_back(b);
            st.edits = edits;
        }
        if (!moved.empty()) {
            update_meta(s, *tile, moved);
            if (gpu) {
                GpuSlot& gs = window->gslots[s];
                for (const std::uint32_t b : moved) if (b < gs.moved.size()) gs.moved[b] = 1;
            } else {
                pages.insert(pages.end(), moved.begin(), moved.end());
                std::sort(pages.begin(), pages.end());
                pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
            }
        }
        if (!pages.empty()) {
            update_meta(s, *tile, pages);
            if (!gpu) {
                JAGE_PROFILE_ZONE("vegetation.grow", "vegetation");
                const Clock::time_point tg = Clock::now();
                const Ground g{tile->codes, tile->samples + 2, 1, tile->surface, tile->samples + 1, std::span<const std::uint8_t>(ground.remap)};
                const auto before = window->stage.grown_blocks();
                window->stage.grow(resident, s, pages, g);
                stats.grown_blocks += window->stage.grown_blocks() - before;
                stats.grow_ms += ms_since(tg);
            } else {
                GpuSlot& gs = window->gslots[s];
                if (fresh) {
                    for (const std::uint32_t a : gs.arena) if (a != kNone) window->free_arena.push_back(a);
                    gs.arena.assign(resident.pages(), kNone);
                    gs.grown.assign(resident.pages(), 0);
                    gs.pending.assign(resident.pages(), 0);
                    gs.moved.assign(resident.pages(), 0);
                }
                gs.generation = sl.generation;
                gs.terrain = tslot;
                for (const std::uint32_t p : pages) if (p < gs.pending.size()) { gs.pending[p] = 1; gs.grown[p] = 0; }
            }
        }
        st.grown = true;
        st.generation = sl.generation;
        st.terrain = tslot;
        ++stats.grown_slots;
    }
    // the plants' level switches: where the greatest height falls below its level's screen fraction, by the view's lines and lod.mesh_threshold as the meshes'
    camera_switches = level_switches(std::tan(v.camera.camera.fov * 0.5f * 3.14159265f / 180.0f), rn::mesh_lod_scale(rs));
    in.switches = camera_switches.at;
    in.settled = camera_switches.settled;
    camera_reach = in.reach_scale;
    const Clock::time_point tc = Clock::now();
    const CullFrame frame = cull_frame(table, resident, in);
    std::vector<BlockBox> all = block_boxes(v, origin);
    std::vector<std::uint32_t> grow_list;
    if (gpu) {
        JAGE_PROFILE_ZONE("vegetation.upload", "vegetation");
        gpu_ring(all, table.greatest_reach, grow_list);
        growing = stats.waiting_blocks != 0;
    }
    stats.cull_ms = ms_since(tc);
    draw_blocks(r, v, frame, origin, all, grow_list, table.greatest_reach * in.reach_scale, cast_on ? window->shade.reach() * in.reach_scale : -1.0f, gpu, out);
    stats.collect_ms = ms_since(t0);
}

std::uint32_t VegetationRenderer::Impl::key_triangles(std::uint32_t key) const {
    if (key >= bake.keys.size()) return 0;
    const KeyBake& k = bake.keys[key];
    const rn::GpuMesh* m = rnd.meshes().mesh(k.mesh);
    return m != nullptr && k.level < m->lods.size() ? m->lods[k.level].index_count / 3 : 0;
}

void VegetationRenderer::Impl::price_plants(const rn::ProceduralView& v, CullFrame& frame, std::span<const BlockBox> cam, bool gpu) {
    JAGE_PROFILE_ZONE("vegetation.triangle-budget", "vegetation");
    for (auto& p : frame.plants) {
        if (p.own) continue;
        const auto* mesh = p.first_key < bake.keys.size() ? rnd.meshes().mesh(bake.keys[p.first_key].mesh) : nullptr;
        const unsigned loaded = mesh != nullptr ? static_cast<unsigned>(mesh->lods.size()) : 0u;
        p.levels = std::min(p.levels, std::max(loaded, 1u));
    }
    const auto held = rnd.level_eye(v.camera.world.transform_point({0, 0, 0}));
    const auto eye = grid_eye(static_cast<double>(held.x) + caster_origin.x, static_cast<double>(held.z) + caster_origin.z, grid.origin_x, grid.origin_z, grid.cell);
    const auto offset = [](std::int32_t chunk, std::uint32_t at, std::int32_t other, std::uint32_t there) {
        return static_cast<std::int32_t>((std::int64_t{chunk} - other) * kEyeUnits + at - there);
    };
    frame.level_dx = offset(frame.eye_chunk_x, frame.eye_x, eye.chunk_x, eye.x);
    frame.level_dz = offset(frame.eye_chunk_z, frame.eye_z, eye.chunk_z, eye.z);
    const auto words = frame_words(frame);
    const auto dx = std::exchange(frame.level_dx, 0), dz = std::exchange(frame.level_dz, 0);
    std::uint64_t stamp = core::xxh64(words.data(), words.size() * sizeof(std::uint32_t), window->price_revision);
    for (const BlockBox& b : cam) stamp = core::hash_combine(stamp, (std::uint64_t{b.slot} << 32) | b.block);
    std::vector<std::uint32_t> costs(table.keys);
    for (std::uint32_t k = 0; k < table.keys; ++k) {
        costs[k] = key_triangles(k);
        stamp = core::hash_combine(stamp, costs[k]);
    }
    auto& prices = window->prices;
    if (!window->priced || stamp != window->price_stamp) {
        window->price_stamp = stamp;
        window->priced = true;
        prices = {};
        const GridEye live{frame.eye_chunk_x, frame.eye_chunk_z, frame.eye_x, frame.eye_z};
        std::vector<Record> grown;
        if (gpu) grown.resize(static_cast<std::size_t>(kBlockCells) * frame.max_places);
        for (const BlockBox& b : cam) {
            const Slot& sl = resident.slot(b.slot);
            std::span<const Record> candidates;
            if (gpu) {
                const auto* tile = tiles.tile(static_cast<std::uint32_t>(sl.x), static_cast<std::uint32_t>(sl.z));
                if (tile == nullptr || static_cast<std::size_t>(b.block + 1) * kBlockCells > sl.cells.size()) continue;
                const Ground g{tile->codes, tile->samples + 2, 1, tile->surface, tile->samples + 1, std::span<const std::uint8_t>(ground.remap)};
                const auto page = std::span<const std::uint32_t>(sl.cells).subspan(static_cast<std::size_t>(b.block) * kBlockCells, kBlockCells);
                grow_block(table_words, g, page, quads, GrowBlock{sl.x, sl.z, b.slot, b.block}, grown);
                candidates = grown;
            } else candidates = window->stage.block(b.slot, b.block);
            for (const Record& rec : candidates) {
                const std::uint32_t key = place_key(frame, rec);
                if (!record_lives(rec) || record_plant(rec) >= frame.plants.size()) continue;
                const PlantFrame& p = frame.plants[record_plant(rec)];
                if (p.own) {
                    const auto range = place_distance2(live, sl.x, sl.z, quads, rec);
                    if (range > p.reach2) continue;
                    if (key < costs.size()) prices.add(0, 1, costs[key]);
                    const auto held2 = place_distance2(eye, sl.x, sl.z, quads, rec);
                    prices.levels([&](unsigned i) { return kept_level(plant_at_error(p, i), rec, static_cast<std::uint32_t>(range), held2); },
                                  [&](unsigned l) { return l == kNoLevel ? 0u : costs[p.first_key + l]; }, 1);
                    continue;
                }
                if (key >= costs.size()) continue;
                if (p.levels <= 1 || (dx == 0 && dz == 0 && key + 1 == p.first_key + p.levels)) { prices.fixed(costs[key]); continue; }
                prices.add(0, 1, costs[key]);
                const auto d2 = place_distance2(eye, sl.x, sl.z, quads, rec);
                const std::uint32_t height = height_share(p.least, rec);
                if (camera_level(p, height, d2) == p.levels - 1) {
                    prices.add(1, rn::kLastError + 1, costs[p.first_key + p.levels - 1]);
                    continue;
                }
                prices.levels([&](unsigned i) { return camera_level(plant_at_error(p, i), height, d2); },
                              [&](unsigned l) { return costs[p.first_key + l]; }, 1);
            }
        }
    }
    error_step = rnd.choose_triangle_error(v.settings, prices);
    full_plants = frame.plants;
    if (error_step != 0) {
        frame.level_dx = dx;
        frame.level_dz = dz;
        caster_screen = eye;
        for (PlantFrame& p : frame.plants) p = plant_at_error(p, error_step);
    }
    camera_cost = prices.at(error_step);
}

// The blocks within `greatest` that meet the frustum, culled and drawn by the stage; those within `cast_reach`, below 0 none, are the casters'.
void VegetationRenderer::Impl::draw_blocks(rn::Renderer& r, const rn::ProceduralView& v, const CullFrame& frame, const Origin& origin, const std::vector<BlockBox>& all,
                                           const std::vector<std::uint32_t>& grow_list, float greatest, float cast_reach, bool gpu, std::vector<rn::VegetationDraw>& out) {
    const std::int64_t t0 = platform::monotonic_ns();
    const auto culled = [&] { stats.cull_ms += static_cast<double>(platform::monotonic_ns() - t0) * 1e-6; };
    std::vector<BlockBox> cam;
    for (const BlockBox& k : all) {
        const Slot& sl = resident.slot(k.slot);
        const bool ready = !gpu || (k.block < window->gslots[k.slot].grown.size() && window->gslots[k.slot].grown[k.block] != 0);
        const bool casts = k.casts && k.d <= cast_reach;
        // a face keeps no level: the blocks past its reach are of no use to it
        if (v.settings.shadows && (casts || !v.capture)) caster_sites.push_back(CasterSite{k.slot, k.block, sl.x, sl.z, k.gx, k.gz, static_cast<float>(grid.origin_x + sl.x * grid.cell - origin.x), static_cast<float>(grid.origin_z + sl.z * grid.cell - origin.z), casts, ready});
        if (ready && k.d <= greatest && k.frustum) cam.push_back(k);
    }
    caster_frame = frame;
    caster_origin = origin;
    if (budget_enabled) price_plants(v, caster_frame, cam, gpu);
    std::sort(cam.begin(), cam.end(), global_order);
    stats.blocks = static_cast<std::uint32_t>(cam.size());
    // the box the draws cover: every camera block's
    schema::Vec3 clo{1e30f, 1e30f, 1e30f}, chi{-1e30f, -1e30f, -1e30f};
    for (const BlockBox& k : cam) { clo = {std::min(clo.x, k.lo.x), std::min(clo.y, k.lo.y), std::min(clo.z, k.lo.z)}; chi = {std::max(chi.x, k.hi.x), std::max(chi.y, k.hi.y), std::max(chi.z, k.hi.z)}; }
    std::vector<rn::VegetationDraw> camera_draws;
    if (gpu) {
        gpu_frame(r, v, caster_frame, origin, cam, grow_list, clo, chi, camera_draws);
        pending.camera = std::move(cam);
        stats.draws = static_cast<std::uint32_t>(camera_draws.size());
        out.insert(out.end(), camera_draws.begin(), camera_draws.end());
        culled();
        return;
    }
    {
        JAGE_PROFILE_ZONE("vegetation.cull", "vegetation");
        std::vector<BlockRef> refs;
        refs.reserve(cam.size());
        for (const BlockBox& k : cam) refs.push_back(BlockRef{k.slot, k.block, window->stage.block(k.slot, k.block)});
        cull(caster_frame, refs, camera);
    }
    culled();
    stats.instances = camera.instances.size();
    camera_cost = 0;
    for (std::uint32_t k = 0; k < camera.counts.size() && k < bake.keys.size(); ++k) {
        camera_cost += static_cast<std::uint64_t>(camera.counts[k]) * key_triangles(k);
        stats.key_instances[k] = camera.counts[k];
        if (bake.keys[k].class_row < stats.class_instances.size()) stats.class_instances[bake.keys[k].class_row] += camera.counts[k];
    }
    // the class buffer: the head, then the camera's list
    std::vector<std::uint32_t> w = head_words(caster_frame, origin, 0);
    for (const Record& rec : camera.instances) w.insert(w.end(), rec.w, rec.w + 4);
    w[15] = static_cast<std::uint32_t>(w.size());
    const rhi::BufferHandle buffer = r.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(w.data()), w.size() * 4), rhi::BufferUsage::Storage, "vegetation-cells");
    // the list's records at the plan's places, then their ranges
    std::vector<rhi::DrawCountRecord> records(table.keys);
    std::vector<rhi::DrawCountRange> ranges(plan.size());
    plan_draws(&camera, buffer, w[14], w[15], clo, chi, &records, &ranges, camera_draws);
    if (cam.empty()) camera_draws.clear();
    cpu_draw_words = record_words(records, ranges);
    if (!camera_draws.empty()) {
        const rhi::BufferHandle draws_buffer = r.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cpu_draw_words.data()), cpu_draw_words.size() * 4),
                                                                     rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, "vegetation-draws");
        for (rn::VegetationDraw& d : camera_draws) d.records = draws_buffer;
    }
    stats.draws = static_cast<std::uint32_t>(camera_draws.size());
    out.insert(out.end(), camera_draws.begin(), camera_draws.end());
}

// A block's casters: the CPU stage's own candidates, else its cells grown here, for the GPU keeps what it grew to itself
void VegetationRenderer::Impl::grow_site(const CasterSite& site, std::vector<Record>& out) const {
    out.clear();
    if (!window->last_gpu) {
        for (const Record& rec : window->stage.block(site.slot, site.block)) if (record_lives(rec) && window->shade.plants()[record_plant(rec)] != 0) out.push_back(rec);
        return;
    }
    const Slot& sl = resident.slot(site.slot);
    const terrain::RenderTile* tile = tiles.tile(static_cast<std::uint32_t>(sl.x), static_cast<std::uint32_t>(sl.z));
    if (tile == nullptr || static_cast<std::size_t>(site.block + 1) * kBlockCells > sl.cells.size()) return;
    const Ground g{tile->codes, tile->samples + 2, 1, tile->surface, tile->samples + 1, std::span<const std::uint8_t>(ground.remap)};
    grow_casters(table_words, g, std::span<const std::uint32_t>(sl.cells).subspan(static_cast<std::size_t>(site.block) * kBlockCells, kBlockCells), quads, GrowBlock{sl.x, sl.z, site.slot, site.block}, window->shade.covers(), window->shade.plants(), out);
}

void VegetationRenderer::Impl::collect_casters(rn::Renderer& r, const rn::ProceduralView& v, std::vector<rn::local_shadows::Box>& boxes) {
    CasterFrame f;
    f.cull = &caster_frame;
    f.error_step = error_step;
    f.screen = caster_screen;
    f.full_plants = full_plants;
    f.eye = GridEye{caster_frame.eye_chunk_x, caster_frame.eye_chunk_z, caster_frame.eye_x, caster_frame.eye_z};
    f.base = static_cast<float>(ground.base - caster_origin.y);
    const rn::SceneWind wind = r.scene_wind();
    f.wind_x = wind.velocity[0];
    f.wind_z = wind.velocity[2];
    f.wind = wind.speed;
    f.seconds = v.settings.effects.motion && std::isfinite(v.settings.time_seconds) ? v.settings.time_seconds : 0.0;
    f.shadow_lod_threshold = v.settings.shadow_lod_threshold;
    f.blown = rn::scene_wind_way(r.frame_override(), f.seconds);
    f.sway_texels = std::clamp(v.settings.vegetation_shadow_sway, 1.0f, 8.0f);
    f.casting = casters && v.settings.vegetation_shadows;
    f.primary = v.primary;
    f.cut = v.cut;
    f.relief = relief.version;
    f.lift = relief.reach;
    f.sites = caster_sites;
    f.grow = [this](const CasterSite& site, std::vector<Record>& out) { grow_site(site, out); };
    if (gusty()) { f.gusts = r.frame_override().gusts; f.open = open_most(r.frame_override().gust_ground); }
    window->shade.look(f);
    window->shade.boxes(boxes);
    stats.caster_blocks = window->shade.blocks_in_reach();
    stats.casters = window->shade.count();
}

void VegetationRenderer::Impl::collect_shadows(rn::Renderer& r, std::span<const rn::ProceduralShadowView> casts, std::vector<std::vector<rn::VegetationDraw>>& out) {
    rn::TriangleDemand demand;
    window->shade.list(casts, caster_lists, budget_enabled ? &demand : nullptr);
    if (budget_enabled) r.price_plant_shadows(demand);
    std::size_t plants = 0;
    for (const CasterList& l : caster_lists) plants += l.plants.instances.size();
    stats.caster_draws = 0;
    if (plants == 0) return;
    // one buffer of the head and every view's list, one of their records and then their ranges
    std::vector<std::uint32_t> w = head_words(caster_frame, caster_origin, 0);
    static_assert(sizeof(Record) == 4 * sizeof(std::uint32_t));
    w.reserve(w.size() + 4 * plants);
    std::vector<rhi::DrawCountRecord> records;
    std::vector<rhi::DrawCountRange> ranges;
    for (std::size_t i = 0; i < caster_lists.size() && i < out.size(); ++i) {
        const Lists& l = caster_lists[i].plants;
        if (l.instances.empty()) continue;
        const auto at = static_cast<std::uint32_t>(w.size());
        w.resize(w.size() + 4 * l.instances.size());
        std::memcpy(w.data() + at, l.instances.data(), l.instances.size() * sizeof(Record));
        for (const PlanDraw& pd : plan) {
            rn::VegetationDraw d;
            d.material = bake.classes[pd.class_row].material;
            d.list_word = at;
            d.first = static_cast<std::uint32_t>(records.size());
            d.counts_known = true;
            for (std::uint32_t k = 0; k < pd.keys; ++k) {
                const std::uint32_t key = plan_keys[pd.keys_at + k];
                if (l.counts[key] == 0) continue;
                if (d.keys.empty()) { d.mesh = bake.keys[key].mesh; d.lod = bake.keys[key].level; }
                d.keys.push_back(rn::VegetationKey{bake.keys[key].mesh, bake.keys[key].level, l.offsets[key], l.counts[key], key});
                if (const auto* work = r.view_work()) for (std::uint32_t j = 0; j < l.counts[key]; ++j) {
                    const Record& rec = l.instances[l.offsets[key] + j];
                    const Slot& sl = resident.slot(record_slot(rec));
                    const float x = static_cast<float>(grid.origin_x + sl.x * grid.cell - caster_origin.x);
                    const float z = static_cast<float>(grid.origin_z + sl.z * grid.cell - caster_origin.z);
                    if (window->shade.outside(rec, x, z, work->camera)) ++d.keys.back().outside;
                }
                records.push_back(key_record(key, l.offsets[key], l.counts[key]));
            }
            if (d.keys.empty()) continue;
            d.max_draws = static_cast<std::uint32_t>(d.keys.size());
            d.range_offset = ranges.size();  // its place among the ranges until the records before them are counted
            ranges.push_back(rhi::DrawCountRange{d.first, d.max_draws});
            out[i].push_back(std::move(d));
        }
    }
    w[15] = static_cast<std::uint32_t>(w.size());
    const std::vector<std::uint32_t> dw = record_words(records, ranges);
    const rhi::BufferHandle buffer = r.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(w.data()), w.size() * 4), rhi::BufferUsage::Storage, "vegetation-casters");
    const rhi::BufferHandle draws = r.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(dw.data()), dw.size() * 4), rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, "vegetation-caster-draws");
    for (std::vector<rn::VegetationDraw>& list : out)
        for (rn::VegetationDraw& d : list) {
            d.buffer = buffer;
            d.records = draws;
            d.words = w[15];
            d.range_offset = records.size() * sizeof(rhi::DrawCountRecord) + d.range_offset * sizeof(rhi::DrawCountRange);
            ++stats.caster_draws;
        }
}

void VegetationRenderer::Impl::gpu_frame(rn::Renderer& r, const rn::ProceduralView& v, const CullFrame& frame, const Origin& origin, const std::vector<BlockBox>& cam, const std::vector<std::uint32_t>& grow_list,
                                         const schema::Vec3& lo, const schema::Vec3& hi, std::vector<rn::VegetationDraw>& camera_draws) {
    rhi::Device& dev = r.device();
    const std::uint32_t keys = table.keys, mp = table.max_places, list_records = capacity * kBlockCells * mp;
    View& view = v.capture ? face_view : window->view;
    std::vector<std::uint32_t> head = head_words(frame, origin, list_records);
    const std::uint32_t camera_at = head[14], words = head[15];
    const std::uint64_t places_words = 2ull * capacity * 128 * mp, counts_words = 2ull * capacity * keys, list_work = places_words + counts_words + capacity + 2 + 3ull * keys;
    // the first gust of a view asks for the room of the bends
    if (view.classes.valid() && words > view.class_words) view.release(dev);
    if (!view.classes.valid()) {
        view.class_words = words;
        view.record_words = static_cast<std::uint32_t>(record_bytes(table.keys) / 4) + 4;  // a plan grows with the levels that arrive, to one draw a key at most; then the lean groups
        view.work_words = static_cast<std::uint32_t>(list_work);
        rhi::BufferDesc bd;
        bd.size = static_cast<std::uint64_t>(view.class_words) * 4;
        bd.usage = rhi::BufferUsage::Storage | rhi::BufferUsage::CopyDest | rhi::BufferUsage::CopySource;
        bd.name = "vegetation-classes";
        view.classes = dev.create_buffer(bd);
        bd.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(view.record_words) * 4, 256);
        bd.usage = rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect | rhi::BufferUsage::CopySource;
        bd.name = "vegetation-draws";
        view.records = dev.create_buffer(bd);
        bd.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(view.work_words) * 4, 256);
        bd.usage = rhi::BufferUsage::Storage | rhi::BufferUsage::CopySource;
        bd.name = "vegetation-work";
        view.work = dev.create_buffer(bd);
        view.late.resize(v.capture ? 0u : dev.frames_in_flight() + 1u);  // nobody asks for a face's totals
        for (Late& l : view.late) {
            bd.size = std::max<std::uint64_t>((3ull * keys + 2) * 4, 256);
            bd.usage = rhi::BufferUsage::CopyDest;
            bd.memory = rhi::MemoryKind::Readback;
            bd.name = "vegetation-counts";
            l.buffer = dev.create_buffer(bd);
        }
        view.fresh = true;
    }
    settle_view(view, false);
    if (!v.capture) publish(view);
    // the frame dispatches when what it reads changed: the frame's integers, the block list, a block grown, a new view
    std::uint64_t h = core::xxh64(head.data() + head[1], static_cast<std::size_t>(head[3] - head[1]) * 4u, 0x5645475354414745ull);
    h = core::hash_combine(h, cam.size());
    for (const BlockBox& b : cam) h = core::hash_combine(h, window->gslots[b.slot].arena[b.block]);
    const bool changed = view.fresh || v.capture || !grow_list.empty() || h != view.last;
    view.last = h;
    view.fresh = false;
    pending.active = true;
    pending.view = &view;
    pending.dispatch = changed;
    stats.dispatched = pending.dispatch;
    if (head != view.head) {
        pending.head_bytes = head.size() * 4;
        pending.head_staging = r.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(head.data()), head.size() * 4), rhi::BufferUsage::CopySource, "vegetation-head-upload");
        view.head = std::move(head);
    }
    // Grow words hold the head, type table and blocks for this window.
    if (!grow_list.empty()) {
        JAGE_PROFILE_ZONE("vegetation.grow", "vegetation");
        std::vector<std::uint32_t> g(gpu::kGrowHead, 0);
        g[gpu::kGrowBlocks] = static_cast<std::uint32_t>(grow_list.size() / gpu::kGrowBlockWords);
        g[gpu::kGrowQuads] = quads;
        g[gpu::kGrowPlaces] = mp;
        g[gpu::kGrowCodes] = ground.codes_index;
        g[gpu::kGrowSurface] = ground.surface_index;
        g[gpu::kGrowTable] = static_cast<std::uint32_t>(g.size());
        g.insert(g.end(), table_words.words.begin(), table_words.words.end());
        g[gpu::kGrowBlockAt] = static_cast<std::uint32_t>(g.size());
        g.insert(g.end(), grow_list.begin(), grow_list.end());
        g[gpu::kGrowWords] = static_cast<std::uint32_t>(g.size());
        g[gpu::kGrowArena] = list_records;
        g[gpu::kGrowCells] = kSlots * resident.pages() * kBlockCells;
        g[gpu::kGrowPages] = resident.pages();
        pending.grow = r.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g.data()), g.size() * 4), rhi::BufferUsage::Storage, "vegetation-grow");
        pending.grow_groups = g[gpu::kGrowBlocks] * 4;
    }
    if (view.head[16] != 0) {
        std::vector<std::uint32_t> p(gpu::kLeanHead, 0);
        p[gpu::kLeanWords] = view.class_words;
        pending.lean = r.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(p.data()), p.size() * 4), rhi::BufferUsage::Storage, "vegetation-lean");
    }
    pending.groups = static_cast<std::uint32_t>(cam.size() * 2);
    // the list's draws over the view's buffers, every draw of the plan: the GPU writes the counts
    if (!cam.empty()) plan_draws(nullptr, view.classes, camera_at, words, lo, hi, nullptr, nullptr, camera_draws);
    for (rn::VegetationDraw& d : camera_draws) d.records = view.records;
    if (cam.empty()) { view.instances = view.triangles = 0; for (auto* counts : {&view.class_instances, &view.key_instances}) std::fill(counts->begin(), counts->end(), 0); }
    if (!v.capture) publish(view);
}

rhi::BufferHandle VegetationRenderer::Impl::pass_words(View& view, const std::vector<BlockBox>& cam, bool test) {
    const std::uint32_t keys = table.keys, mp = table.max_places, list_records = capacity * kBlockCells * mp;
    const std::uint32_t camera_at = view.head[14], places_words = list_records;
    JAGE_PROFILE_ZONE("vegetation.count", "vegetation");
    std::vector<std::uint32_t> p(gpu::kPassHead, 0);
    p[gpu::kPassBlocks] = static_cast<std::uint32_t>(cam.size());
    p[gpu::kPassPlaces] = mp;
    p[gpu::kPassKeys] = keys;
    p[gpu::kPassFrame] = view.head[1];
    p[gpu::kPassList] = camera_at;
    p[gpu::kPassClassWords] = view.class_words;
    p[gpu::kPassPlacesAt] = 0;
    p[gpu::kPassCountsAt] = static_cast<std::uint32_t>(places_words);
    p[gpu::kPassTotalsAt] = view.work_words - 2 * keys;
    p[gpu::kPassWorkWords] = view.work_words;
    p[gpu::kPassRecordWords] = view.record_words;
    p[gpu::kPassDraws] = static_cast<std::uint32_t>(plan.size());
    p[gpu::kPassArena] = list_records;
    p[gpu::kPassArgs] = view.record_words - 4;
    p[gpu::kPassLeans] = std::min(list_records, gpu::kLeanMost);
    p[gpu::kPassBlockAt] = static_cast<std::uint32_t>(p.size());
    for (const BlockBox& b : cam) p.push_back(window->gslots[b.slot].arena[b.block]);
    p[gpu::kPassKeyAt] = static_cast<std::uint32_t>(p.size());
    for (std::uint32_t k = 0; k < keys; ++k) {
        const rhi::DrawCountRecord rec = key_record(k, 0, 0);
        p.insert(p.end(), {rec.indices, rec.first_index, static_cast<std::uint32_t>(rec.base_vertex), rec.index_buffer});
    }
    p[gpu::kPassDrawAt] = static_cast<std::uint32_t>(p.size());
    const std::uint32_t keys_at = static_cast<std::uint32_t>(p.size() + plan.size() * 4);
    for (std::size_t d = 0; d < plan.size(); ++d)
        p.insert(p.end(), {plan[d].first, plan[d].keys, keys_at + plan[d].keys_at, static_cast<std::uint32_t>((ranges_at() + d * sizeof(rhi::DrawCountRange)) / 4)});
    p.insert(p.end(), plan_keys.begin(), plan_keys.end());
    if (test) {
        p[gpu::kPassMask] = places_words + 2 * capacity * keys;
        p[gpu::kPassBoxes] = static_cast<std::uint32_t>(p.size());
        // The block already covers ground heights, sink, relief and front reach. Include the rotated mesh, lean and wave.
        float side = 0, down = 0, up = 0;
        for (const KeyBake& key : bake.keys) {
            const rn::GpuMesh* mesh = rnd.meshes().mesh(key.mesh);
            if (!mesh || key.plant >= table.source.plants.size()) continue;
            const auto& plant = table.source.plants[key.plant];
            const float scale = plant.max_height / std::max(plant.mesh_height, 1e-4f);
            const auto& lo = mesh->bounds_min;
            const auto& hi = mesh->bounds_max;
            const float y = std::max(std::abs(lo.y), std::abs(hi.y)) * scale + (1 - plant.lean) * std::max(kFootFall, kFootRise);
            const float radius = scale * std::hypot(std::max(std::abs(lo.x), std::abs(hi.x)), std::max(std::abs(lo.z), std::abs(hi.z))) + plant.lean * y;
            const float wave = 0.8f * plant.wind * plant.max_height;
            side = std::max(side, radius + std::max(wave, plant.max_height));
            down = std::max(down, std::max(0.0f, -lo.y * scale) + 0.5f * wave * wave);
            up = std::max(up, std::max(0.0f, y + radius - tallest));
        }
        for (const BlockBox& b : cam) {
            for (float f : {b.lo.x - side, b.lo.y - down, b.lo.z - side, b.hi.x + side, b.hi.y + up, b.hi.z + side})
                p.push_back(std::bit_cast<std::uint32_t>(f));
        }
    }
    p[gpu::kPassWords] = static_cast<std::uint32_t>(p.size());
    return rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(p.data()), p.size() * 4), rhi::BufferUsage::Storage, "vegetation-pass");
}

void VegetationRenderer::Impl::record_camera(rn::Renderer& r, rendergraph::Graph& graph, rn::VegetationOcclusion depth, bool full_first) {
    if (!pending.active) return;
    Pending p = std::move(pending);
    pending = Pending{};
    View& view = *p.view;
    auto camera_blocks = std::move(p.camera);
    const bool test = depth.frame.valid() && !camera_blocks.empty();
    if (test) {
        view.fresh = true;
        stats.dispatched = p.dispatch = true;
    }
    if (full_first) {
        pending.active = pending.dispatch = true;
        pending.view = &view;
        pending.lean = p.lean;
        pending.groups = p.groups;
    }
    gpu::Buffers b;
    b.cells = window->cells_buffer;
    b.arena = window->arena_buffer;
    b.grow = p.grow;
    b.classes = view.classes;
    b.work = view.work;
    b.records = view.records;
    namespace rg = rendergraph;
    const gpu::Kernels* k = &kernels;
    if (p.cells_staging.valid() || p.head_staging.valid()) {
        rg::PassDesc u;
        u.name = "vegetation-upload";
        u.side_effects = true;
        u.prologue = [p, b](rg::PassContext& ctx) {
            const rhi::BufferBarrier to[] = {{b.cells, rhi::ResourceState::Common, rhi::ResourceState::CopyDest}, {b.classes, rhi::ResourceState::Common, rhi::ResourceState::CopyDest}};
            ctx.list.barrier({}, to);
            for (const auto& c : p.cell_copies) ctx.list.copy_buffer(p.cells_staging, c[0], b.cells, c[1], c[2]);
            if (p.head_staging.valid()) ctx.list.copy_buffer(p.head_staging, 0, b.classes, 0, p.head_bytes);
            const rhi::BufferBarrier back[] = {{b.cells, rhi::ResourceState::CopyDest, rhi::ResourceState::Common}, {b.classes, rhi::ResourceState::CopyDest, rhi::ResourceState::Common}};
            ctx.list.barrier({}, back);
        };
        (void)graph.add_pass(std::move(u));
    }
    const auto kernel_pass = [&](const char* name, std::initializer_list<rhi::BufferHandle> written, std::function<void(rhi::CommandList&)> run) {
        rg::PassDesc d;
        d.name = name;
        d.side_effects = true;
        std::vector<rhi::BufferHandle> w(written);
        d.execute = [w, run = std::move(run)](rg::PassContext& ctx) {
            std::vector<rhi::BufferBarrier> to, uav, back;
            for (const rhi::BufferHandle h : w) {
                to.push_back({h, rhi::ResourceState::Common, rhi::ResourceState::ShaderWrite});
                back.push_back({h, rhi::ResourceState::ShaderWrite, rhi::ResourceState::Common});
            }
            ctx.list.barrier({}, to);
            run(ctx.list);
            ctx.list.barrier({}, back);
        };
        return d;
    };
    if (p.grow_groups != 0) {
        rg::PassDesc d = kernel_pass("vegetation-grow", {b.arena}, [k, b, groups = p.grow_groups](rhi::CommandList& list) { gpu::dispatch(list, *k, gpu::kGrow, b, groups); });
        (void)graph.add_pass(std::move(d));
    }
    // every record's bend for this frame, behind the list as it stands
    const auto lean = [&] {
        if (!p.lean.valid()) return;
        b.camera = r.scene_lighting().camera;
        b.pass = p.lean;
        (void)graph.add_pass(kernel_pass("vegetation-lean", {b.classes}, [k, b, args = (view.record_words - 4ull) * 4](rhi::CommandList& list) { gpu::dispatch(list, *k, gpu::kLean, b, 0, b.records, args); }));
    };
    if (!p.dispatch) {
        if (full_first) pending.camera = std::move(camera_blocks);
        return lean();
    }
    b.pass = pass_words(view, camera_blocks, test);
    if (full_first) pending.camera = std::move(camera_blocks);
    if (test) {
        rg::PassDesc mask;
        mask.name = "vegetation-occlusion";
        mask.side_effects = true;
        mask.reads = {rg::ResourceUse{depth.pyramid, rg::Access::ShaderRead}};
        b.frame = depth.frame;
        mask.execute = [k, b, depth, groups = (p.groups / 2 + 127) / 128](rg::PassContext& ctx) mutable {
            b.pyramid = ctx.buffer(depth.pyramid);
            const rhi::BufferBarrier to[] = {{b.work, rhi::ResourceState::Common, rhi::ResourceState::ShaderWrite}};
            const rhi::BufferBarrier back[] = {{b.work, rhi::ResourceState::ShaderWrite, rhi::ResourceState::Common}};
            ctx.list.barrier({}, to);
            gpu::dispatch(ctx.list, *k, gpu::kVisibility, b, groups);
            ctx.list.barrier({}, back);
        };
        (void)graph.add_pass(std::move(mask));
    }
    const auto run = [&](gpu::Kernel kernel, std::uint32_t groups) { return [k, b, kernel, groups](rhi::CommandList& list) { gpu::dispatch(list, *k, kernel, b, groups); }; };
    (void)graph.add_pass(kernel_pass("vegetation-count", {b.work, b.classes}, run(gpu::kCount, p.groups)));
    (void)graph.add_pass(kernel_pass("vegetation-scan", {b.work, b.records}, run(gpu::kScan, 1)));
    rg::PassDesc scatter = kernel_pass("vegetation-scatter", {b.classes, b.work}, run(gpu::kScatter, p.groups));
    if (full_first || view.late.empty()) { (void)graph.add_pass(std::move(scatter)); return lean(); }
    // the list's per-key totals into this frame's readback slot: the statistics of a later frame
    Late& late = view.late[r.frame_index() % view.late.size()];
    // a slot whose read-back is still open is not written: this frame's totals are not read
    const bool slot_free = !late.read.open(r.device());
    if (slot_free) {
        late.read.clear();
        late.pending = true;
        late.serial = ++view.serial;
        late.frame = r.device().frame_index();
    }
    const std::uint64_t keys = table.keys, totals = (view.work_words - 3 * keys - 2) * 4;
    scatter.epilogue = [b, readback = slot_free ? late.buffer : rhi::BufferHandle{}, keys, totals](rg::PassContext& ctx) {
        if (!readback.valid()) return;
        const rhi::BufferBarrier to[] = {{b.work, rhi::ResourceState::Common, rhi::ResourceState::CopySource}};
        ctx.list.barrier({}, to);
        ctx.list.copy_buffer(b.work, totals, readback, 0, (3 * keys + 2) * 4);
        const rhi::BufferBarrier back[] = {{b.work, rhi::ResourceState::CopySource, rhi::ResourceState::Common}};
        ctx.list.barrier({}, back);
    };
    (void)graph.add_pass(std::move(scatter));
    lean();
}

bool VegetationRenderer::read_lists(StageLists& out, std::string& error) {
    return impl_->read_lists(out, error);
}

bool VegetationRenderer::Impl::describe_view(rn::ViewWork& work, std::string& error) {
    StageLists lists;
    if (stats.blocks != 0 && !read_lists(lists, error)) return false;
    const auto& camera_lists = lists.camera;
    const GridEye eye{caster_frame.eye_chunk_x, caster_frame.eye_chunk_z, caster_frame.eye_x, caster_frame.eye_z};
    const auto& original = error_step != 0 && !full_plants.empty() ? full_plants : caster_frame.plants;
    work.keys.resize(bake.keys.size());
    for (std::uint32_t k = 0; k < bake.keys.size(); ++k) {
        const auto plant = bake.keys[k].plant;
        if (plant >= original.size()) continue;
        const PlantFrame& p = original[plant];
        auto& key = work.keys[k];
        key.level = k - p.first_key;
        if (k >= camera_lists.counts.size()) continue;
        key.count = camera_lists.counts[k];
        if (key.count != 0 && (k >= camera_lists.offsets.size() || static_cast<std::size_t>(camera_lists.offsets[k]) + key.count > camera_lists.instances.size())) {
            error = "the plant list exceeds its instance buffer";
            return false;
        }
        for (std::uint32_t j = 0; j < key.count; ++j) {
            const Record& rec = camera_lists.instances[camera_lists.offsets[k] + j];
            const Slot& sl = resident.slot(record_slot(rec));
            const auto d2 = place_distance2(eye, sl.x, sl.z, quads, rec);
            const bool first = place_level(p, rec, d2).level == 0;
            work.plants.add(first, key.level == 0, p.levels <= 1, error_step != 0 && first && key.level != 0);
        }
    }
    const auto hidden = [&]<class Stats>(const Stats& s) {
        if constexpr (requires { s.occlusion_tested_blocks; s.occluded_blocks; s.occluded_instances; }) {
            work.occlusion.emplace_back("occlusion_tested_blocks", static_cast<std::uint64_t>(s.occlusion_tested_blocks));
            work.occlusion.emplace_back("occluded_blocks", static_cast<std::uint64_t>(s.occluded_blocks));
            work.occlusion.emplace_back("occluded_instances", static_cast<std::uint64_t>(s.occluded_instances));
        }
    };
    hidden(stats);
    return true;
}

bool VegetationRenderer::Impl::read_lists(StageLists& out, std::string& error) {
    Impl& m = *this;
    out = StageLists{};
    out.casters = m.caster_lists;
    if (!m.stats.gpu) {
        out.camera = m.camera;
        out.draw_words = m.cpu_draw_words;
        return true;
    }
    Impl::View& v = window->view;
    if (!v.classes.valid()) { error = "the GPU stage drew no frame"; return false; }
    rhi::Device& dev = m.rnd.device();
    dev.wait_idle();
    const std::uint32_t keys = m.table.keys;
    const std::uint64_t class_bytes = static_cast<std::uint64_t>(v.class_words) * 4, record_bytes = m.record_bytes(m.plan.size());
    const std::uint64_t totals = (v.work_words - 2ull * keys) * 4;
    rhi::BufferDesc bd;
    bd.size = class_bytes + record_bytes + keys * 8ull;
    bd.usage = rhi::BufferUsage::CopyDest;
    bd.memory = rhi::MemoryKind::Readback;
    bd.name = "vegetation-lists-readback";
    const rhi::BufferHandle rb = dev.create_buffer(bd);
    rhi::CommandList* cl = dev.create_command_list(rhi::QueueType::Graphics, "vegetation-lists-readback");
    cl->begin();
    const rhi::BufferBarrier to[] = {{v.classes, rhi::ResourceState::Common, rhi::ResourceState::CopySource}, {v.records, rhi::ResourceState::Common, rhi::ResourceState::CopySource}, {v.work, rhi::ResourceState::Common, rhi::ResourceState::CopySource}};
    cl->barrier({}, to);
    cl->copy_buffer(v.classes, 0, rb, 0, class_bytes);
    cl->copy_buffer(v.records, 0, rb, class_bytes, record_bytes);
    cl->copy_buffer(v.work, totals, rb, class_bytes + record_bytes, keys * 8ull);
    const rhi::BufferBarrier back[] = {{v.classes, rhi::ResourceState::CopySource, rhi::ResourceState::Common}, {v.records, rhi::ResourceState::CopySource, rhi::ResourceState::Common}, {v.work, rhi::ResourceState::CopySource, rhi::ResourceState::Common}};
    cl->barrier({}, back);
    cl->end();
    rhi::CommandList* lists[] = {cl};
    dev.wait(rhi::QueueType::Graphics, dev.submit(rhi::QueueType::Graphics, lists));
    const auto* w = static_cast<const std::uint32_t*>(dev.map(rb));
    if (w != nullptr) {
        const std::uint32_t camera_at = w[14], list_records = ((w[16] != 0 ? w[16] : w[15]) - camera_at) / 4;
        const std::uint32_t* totals_words = w + (class_bytes + record_bytes) / 4;
        Lists& o = out.camera;
        o.counts.resize(keys);
        o.offsets.resize(keys);
        std::uint64_t total = 0;
        for (std::uint32_t k = 0; k < keys; ++k) { o.counts[k] = totals_words[k * 2]; o.offsets[k] = totals_words[k * 2 + 1]; total += o.counts[k]; }
        o.instances.resize(static_cast<std::size_t>(std::min<std::uint64_t>(total, list_records)));
        std::memcpy(o.instances.data(), w + camera_at, o.instances.size() * sizeof(Record));
        const std::uint32_t bent = w[16] != 0 ? std::min(static_cast<std::uint32_t>(o.instances.size()), w[17]) : 0;
        out.camera_bends.assign(w + w[16], w + w[16] + bent);
        out.draw_words.assign(w + class_bytes / 4, w + (class_bytes + record_bytes) / 4);
    }
    dev.unmap(rb);
    dev.destroy_command_list(cl);
    dev.destroy(rb);
    if (w == nullptr) { error = "the GPU stage's lists did not read back"; return false; }
    return true;
}

namespace {
bool quads_fit(terrain::TerrainRenderer& tiles, std::string& error) {
    const std::uint32_t quads = tiles.ground().quads;
    if (quads != 0 && quads <= kMaxQuads) return true;
    error = "the terrain's " + std::to_string(quads) + " quads a chunk axis: vegetation cells take 1 to " + std::to_string(kMaxQuads);
    return false;
}
}  // namespace

std::unique_ptr<VegetationRenderer> VegetationRenderer::create(rn::Renderer& r, terrain::TerrainRenderer& tiles, const scene::WorldGrid& grid, Table table, const BakeSources& sources, std::string& error, const PreparedTable* prepared) {
    TableBake bake;
    if (!quads_fit(tiles, error)) return nullptr;
    if (!bake_table(r, table, sources, own_key(), bake, error, prepared)) { drop_bake(r, bake); return nullptr; }
    return create(r, tiles, grid, std::move(table), std::move(bake), error);
}

std::unique_ptr<VegetationRenderer> VegetationRenderer::create(rn::Renderer& r, terrain::TerrainRenderer& tiles, const scene::WorldGrid& grid, Table table, TableBake bake, std::string& error) {
    auto m = std::make_unique<Impl>(r, tiles, grid, std::move(table));
    m->ground = tiles.ground();
    m->quads = m->ground.quads;
    if (!quads_fit(tiles, error)) return nullptr;
    m->shift = slope_shift(m->ground.quantum, m->ground.spacing);
    m->table_words = table_buffer(m->table, m->quads, m->shift, m->ground.remap);
    m->resident.configure(m->quads, grid.count_x, grid.count_z, static_cast<std::uint32_t>(m->table.covers.size()));
    m->bake = std::move(bake);
    for (const VegetationPlant& p : m->table.source.plants) {
        m->tallest = std::max({m->tallest, p.max_height * 1.2f, p.lean < 1.0f ? kFootRise : 0.0f});
        m->deepest = std::max(m->deepest, p.sink + (1.0f - p.lean) * kFootFall);
    }
    m->windows.push_back(std::make_unique<Impl::Window>(*m));
    m->window = m->windows.front().get();
    m->make_plan();
    r.set_vegetation_source(m.get());
    return std::unique_ptr<VegetationRenderer>(new VegetationRenderer(std::move(m)));
}

VegetationRenderer::VegetationRenderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
    const std::lock_guard lock(live_mutex());
    live().push_back(this);
}
VegetationRenderer::~VegetationRenderer() {
    const std::lock_guard lock(live_mutex());
    std::erase(live(), this);
}
bool VegetationRenderer::admit(std::int32_t x, std::int32_t z, std::span<const std::uint8_t> stream, std::string& error) { return impl_->resident.admit(x, z, stream, error); }
void VegetationRenderer::evict(std::int32_t x, std::int32_t z) { impl_->resident.evict(x, z); }
bool VegetationRenderer::set_cells(std::int32_t x, std::int32_t z, CellRect rect, std::span<const std::uint32_t> cells, std::string& error) { return impl_->resident.set_cells(x, z, rect, cells, error); }
bool VegetationRenderer::get_cells(std::int32_t x, std::int32_t z, CellRect rect, std::vector<std::uint32_t>& out, std::string& error) const { return impl_->resident.get_cells(x, z, rect, out, error); }
VegetationRenderer* VegetationRenderer::of(const rn::Renderer& r) noexcept {
    const std::lock_guard lock(live_mutex());
    for (VegetationRenderer* v : live()) if (r.vegetation_source() == v->impl_.get()) return v;
    return nullptr;
}
void VegetationRenderer::set_drawn(bool on) noexcept { impl_->drawn = on; }
void VegetationRenderer::set_casters(bool on) noexcept { impl_->casters = on; }
void scene_detail::BlockControl::filter(VegetationRenderer& cells, bool enabled) { cells.impl_->filter_blocks = enabled; }
rn::VegetationFeedback scene_detail::BlockControl::feedback(const VegetationRenderer& cells) { return cells.impl_->feedback(); }
void VegetationRenderer::set_stage(StageMode mode) noexcept { impl_->mode = mode; }
void VegetationRenderer::set_upload_budget(std::uint64_t bytes) noexcept { impl_->budget = std::max<std::uint64_t>(bytes, kPageBytes); }
const RenderStats& VegetationRenderer::stats() const noexcept { return impl_->stats; }
const VegetationTable& VegetationRenderer::cover_table() const noexcept { return impl_->table.source; }
const Resident& VegetationRenderer::resident() const noexcept { return impl_->resident; }
const TableBake& VegetationRenderer::bake() const noexcept { return impl_->bake; }
const Lists& VegetationRenderer::camera_lists() const noexcept { return impl_->camera; }
const std::vector<CasterList>& VegetationRenderer::caster_lists() const noexcept { return impl_->caster_lists; }
std::vector<SuppressedCells> VegetationRenderer::suppressed() const {
    const Impl& m = *impl_;
    std::map<std::tuple<std::int32_t, std::int32_t, std::uint32_t, std::uint32_t>, std::uint32_t> count;
    for (std::uint32_t s = 0; s < kSlots; ++s) {
        const Slot& sl = m.resident.slot(s);
        if (!sl.used || sl.x < 0 || sl.z < 0) continue;
        const terrain::RenderTile* tile = m.tiles.tile(static_cast<std::uint32_t>(sl.x), static_cast<std::uint32_t>(sl.z));
        if (tile == nullptr || tile->samples != m.quads + 1) continue;
        for (std::uint32_t z = 0; z < m.quads; ++z)
            for (std::uint32_t x = 0; x < m.quads; ++x) {
                const Cell c = cell_of(sl.cells[paged_index(m.quads, x, z)]);
                if (c.type == 0 || c.density == 0 || c.growth == 0) continue;
                const std::uint32_t layer = tile->quad(static_cast<int>(x), static_cast<int>(z));
                if (layer < 255 && !cover_grows_on(m.table, c.type, layer)) ++count[{sl.x, sl.z, c.type, layer}];
            }
    }
    std::vector<SuppressedCells> out;
    for (const auto& [k, n] : count) out.push_back({std::get<0>(k), std::get<1>(k), std::get<2>(k), std::get<3>(k), n});
    return out;
}

namespace {
[[maybe_unused]] const bool g_census = (rn::register_shader_census(&gpu::census), true);
}  // namespace

bool has_drawn_cells(const rn::Renderer& r) noexcept { return VegetationRenderer::of(r) != nullptr; }
bool set_drawn_cells(rn::Renderer& r, std::int32_t chunk_x, std::int32_t chunk_z, CellRect rect, std::span<const std::uint32_t> cells, std::string& error) {
    VegetationRenderer* v = VegetationRenderer::of(r);
    if (v == nullptr) { error = "no vegetation cells draw on this renderer"; return false; }
    return v->set_cells(chunk_x, chunk_z, rect, cells, error);
}
bool get_drawn_cells(const rn::Renderer& r, std::int32_t chunk_x, std::int32_t chunk_z, CellRect rect, std::vector<std::uint32_t>& out, std::string& error) {
    const VegetationRenderer* v = VegetationRenderer::of(r);
    if (v == nullptr) { error = "no vegetation cells draw on this renderer"; return false; }
    return v->get_cells(chunk_x, chunk_z, rect, out, error);
}
std::vector<DrawnLevel> VegetationRenderer::levels(std::size_t plant) const {
    std::vector<DrawnLevel> out;
    const Impl& m = *impl_;
    if (plant >= m.table.plants.size()) return out;
    const CompiledPlant& row = m.table.plants[plant];
    const VegetationPlant& v = m.table.source.plants[plant];
    for (std::uint32_t l = 0; l < row.levels && row.first_key + l < m.bake.keys.size(); ++l) {
        const std::uint32_t k = row.first_key + l;
        const KeyBake& key = m.bake.keys[k];
        const rn::GpuMesh* mesh = m.rnd.meshes().mesh(key.mesh);
        DrawnLevel o;
        o.mesh = m.table.key_meshes[k].mesh;
        if (mesh != nullptr && key.level < mesh->lods.size()) o.triangles = mesh->lods[key.level].index_count / 3;
        if (l > 0) {
            o.from = plant < m.camera_switches.at.size() ? std::min(m.camera_switches.at[plant][l - 1], v.reach) : v.reach;
            if (row.own && v.own_levels[l - 1].from > 0) o.from = v.own_levels[l - 1].from;
            o.from *= m.camera_reach;
            if (m.error_step != 0) o.from /= rn::level_error(m.error_step);
        }
        if (l > 0 && row.own) o.share = v.own_levels[l - 1].share;
        if (k < m.stats.key_instances.size()) o.places = m.stats.key_instances[k];
        out.push_back(o);
    }
    return out;
}
bool drawn_levels(const rn::Renderer& r, std::uint32_t plant, std::vector<double>& out) {
    out.clear();
    const VegetationRenderer* v = VegetationRenderer::of(r);
    if (v == nullptr) return false;
    for (const DrawnLevel& l : v->levels(plant)) out.insert(out.end(), {static_cast<double>(l.triangles), static_cast<double>(l.from), static_cast<double>(l.share), static_cast<double>(l.places)});
    return !out.empty();
}
bool drawn_stats(const rn::Renderer& r, std::uint64_t (&out)[kDrawnStats]) noexcept {
    const VegetationRenderer* v = VegetationRenderer::of(r);
    if (v == nullptr) return false;
    const RenderStats& st = v->stats();
    const std::uint64_t values[kDrawnStats] = {st.slots, st.grown_slots, st.blocks, st.caster_blocks, st.draws, st.caster_draws, st.instances, st.casters, st.grown_blocks, st.frames,
                                               st.gpu ? 1u : 0u, st.dispatched ? 1u : 0u, st.frame_grown, st.frame_pages, st.waiting_blocks, st.frame_bytes, st.pages_uploaded, st.bytes_uploaded,
                                               st.occlusion_tested_blocks, st.occluded_blocks, st.occluded_instances};
    for (std::uint32_t i = 0; i < kDrawnStats; ++i) out[i] = values[i];
    return true;
}

}  // namespace jage::vegetation
