#include "jage/renderer/preview.hpp"
// source: own, manual 15 "Test scene and references"
#include "jage/core/detmath.hpp"
#include "jage/renderer/project_assets.hpp"
#include "material_steps.hpp"
#include "project_diffusion.hpp"
#include "jage/renderer/cloth.hpp"
#include "jage/renderer/sprite_assets.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <unordered_map>

#include "jage/assets/assets.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/packages.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/impostors_beside.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/paths.hpp"

namespace jage::renderer {
namespace {
assets::Vec4 tangent_for(const assets::Vec3& n) { const assets::Vec3 up = std::fabs(n.y) < 0.99f ? assets::Vec3{0, 1, 0} : assets::Vec3{1, 0, 0}; const assets::Vec3 t{up.y * n.z - up.z * n.y, up.z * n.x - up.x * n.z, up.x * n.y - up.y * n.x}; const float l = std::sqrt(t.x * t.x + t.y * t.y + t.z * t.z); return {t.x / l, t.y / l, t.z / l, 1}; }
void finish(assets::MeshPrimitive& p) {
    if (!p.positions.empty()) { p.bounds_min = p.bounds_max = p.positions[0]; for (const assets::Vec3& v : p.positions) { p.bounds_min.x = std::min(p.bounds_min.x, v.x); p.bounds_min.y = std::min(p.bounds_min.y, v.y); p.bounds_min.z = std::min(p.bounds_min.z, v.z); p.bounds_max.x = std::max(p.bounds_max.x, v.x); p.bounds_max.y = std::max(p.bounds_max.y, v.y); p.bounds_max.z = std::max(p.bounds_max.z, v.z); } }
    if (p.tangents.size() != p.positions.size()) { p.tangents.clear(); for (const assets::Vec3& n : p.normals) p.tangents.push_back(tangent_for(n)); }
    if (p.colors.size() != p.positions.size()) p.colors.assign(p.positions.size(), assets::Vec4{1, 1, 1, 1});
}
}  // namespace

assets::MeshPrimitive make_cube(float size) {
    assets::MeshPrimitive p;
    p.name = "cube";
    const float h = size / 2;
    const float faces[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (int f = 0; f < 6; ++f) {
        const assets::Vec3 n{faces[f][0], faces[f][1], faces[f][2]};
        const assets::Vec3 u = std::fabs(n.y) > 0.5f ? assets::Vec3{1, 0, 0} : assets::Vec3{n.z, 0, -n.x};
        const assets::Vec3 v{n.y * u.z - n.z * u.y, n.z * u.x - n.x * u.z, n.x * u.y - n.y * u.x};
        const std::uint32_t base = static_cast<std::uint32_t>(p.positions.size());
        for (int i = 0; i < 4; ++i) {
            const float su = (i == 1 || i == 2) ? 1.0f : -1.0f, sv = (i >= 2) ? 1.0f : -1.0f;
            p.positions.push_back({n.x * h + u.x * h * su + v.x * h * sv, n.y * h + u.y * h * su + v.y * h * sv, n.z * h + u.z * h * su + v.z * h * sv});
            p.normals.push_back(n);
            p.uv0.push_back({su * 0.5f + 0.5f, sv * 0.5f + 0.5f});
        }
        const std::uint32_t idx[6] = {base, base + 1, base + 2, base, base + 2, base + 3};
        p.indices.insert(p.indices.end(), idx, idx + 6);
    }
    finish(p);
    return p;
}

assets::MeshPrimitive make_sphere(float radius, std::uint32_t segments, std::uint32_t rings) {
    assets::MeshPrimitive p;
    p.name = "sphere";
    for (std::uint32_t r = 0; r <= rings; ++r) {
        const float v = static_cast<float>(r) / static_cast<float>(rings), phi = v * 3.14159265f;
        for (std::uint32_t s = 0; s <= segments; ++s) {
            const float u = static_cast<float>(s) / static_cast<float>(segments), theta = u * 2 * 3.14159265f;
            double sp = 0, cp = 1, st = 0, ct = 1;
            core::detmath::sincos(static_cast<double>(phi), sp, cp);
            core::detmath::sincos(static_cast<double>(theta), st, ct);
            const assets::Vec3 n{static_cast<float>(sp) * static_cast<float>(ct), static_cast<float>(cp), static_cast<float>(sp) * static_cast<float>(st)};
            p.positions.push_back({n.x * radius, n.y * radius, n.z * radius});
            p.normals.push_back(n);
            p.uv0.push_back({u, v});
        }
    }
    for (std::uint32_t r = 0; r < rings; ++r) for (std::uint32_t s = 0; s < segments; ++s) {
        const std::uint32_t a = r * (segments + 1) + s, b = a + segments + 1;
        const std::uint32_t idx[6] = {a, a + 1, b, a + 1, b + 1, b};
        p.indices.insert(p.indices.end(), idx, idx + 6);
    }
    finish(p);
    return p;
}

assets::MeshPrimitive make_plane(float size, std::uint32_t subdivisions) {
    assets::MeshPrimitive p;
    p.name = "plane";
    const float h = size / 2;
    for (std::uint32_t y = 0; y <= subdivisions; ++y) for (std::uint32_t x = 0; x <= subdivisions; ++x) {
        const float u = static_cast<float>(x) / static_cast<float>(subdivisions), v = static_cast<float>(y) / static_cast<float>(subdivisions);
        p.positions.push_back({-h + u * size, 0, -h + v * size});
        p.normals.push_back({0, 1, 0});
        p.uv0.push_back({u * 4, v * 4});
    }
    for (std::uint32_t y = 0; y < subdivisions; ++y) for (std::uint32_t x = 0; x < subdivisions; ++x) {
        const std::uint32_t a = y * (subdivisions + 1) + x, b = a + subdivisions + 1;
        const std::uint32_t idx[6] = {a, b, a + 1, a + 1, b, b + 1};
        p.indices.insert(p.indices.end(), idx, idx + 6);
    }
    finish(p);
    return p;
}

std::vector<std::uint8_t> make_checker(std::uint32_t size, std::uint32_t cells) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const bool on = ((x * cells / size) + (y * cells / size)) % 2 == 0;
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = on ? 230 : 40; p[1] = on ? 230 : 60; p[2] = on ? 230 : 90; p[3] = on ? 255 : 0;
    }
    return px;
}

bool add_global_volume(Renderer& renderer, ecs::World& world, std::string_view path, std::string& error) {
    link_post_components();
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read " + std::string(path); return false; }
    VolumeProfile profile;
    core::json::Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(text, doc, perr)) { error = "volume profile is not JSON (a .volume.json file): " + std::string(path); return false; }
    if (!profile.from_json(doc, error)) return false;
    if (profile.name.empty()) profile.name = [](std::string_view p_) { const std::string_view n_ = platform::file_name(p_); return std::string(n_.substr(0, n_.size() - platform::extension(n_).size())); }(path);
    const std::uint64_t id = core::fnv1a64(path);
    renderer.volumes().bind_profile(id, profile);
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Volume>()};
    const ecs::Entity e = world.create(types);
    Volume* vol = world.get<Volume>(e);
    vol->global = true;
    vol->weight = 1;
    vol->profile.id = id;
    ecs::Query cams(world, ecs::QueryDesc{{ecs::type_id<Camera>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : cams.chunks()) for (const ecs::Entity c : v.entities()) world.get<Camera>(c)->post_processing = true;
    world.advance_tick();
    return true;
}

namespace {

// Whether a texture reference names a map of one of the project's models (assets/model_material.hpp).
bool model_texture(assets::Database& db, const std::string& reference, assets::ModelTextureRole* role) {
    std::string model, image;
    assets::ModelTextureRole r{};
    if (reference.find('#') == std::string::npos || !assets::parse_model_texture_reference(reference, model, r, image)) return false;
    const auto rec = db.find_path(model);
    if (rec == nullptr || rec->kind != assets::Kind::Model) return false;
    if (role != nullptr) *role = r;
    return true;
}

}  // namespace

namespace {
std::string resolve_manifest_ref(const assets::Manifest& manifest, const std::string& reference) {
    if (reference.empty()) return {};
    if (reference.rfind("guid:", 0) == 0) {
        const assets::ManifestEntry* m = manifest.find_legacy(reference.substr(5));
        return m != nullptr ? m->path : std::string();
    }
    if (reference.size() == 16) {
        if (const assets::AssetId parsed = assets::AssetId::parse(reference); parsed.valid()) {
            const assets::AssetId resolved = manifest.resolve(parsed);
            if (const assets::ManifestEntry* m = manifest.find(resolved)) return m->path;
            if (const auto part = manifest.find_part(resolved); part.first != nullptr) return part.first->path;
            return {};
        }
    }
    return reference;
}

ProjectTextureLoaders texture_loaders(assets::Database& db, Renderer* renderer) {
    // textures by path below the assets folder, asset id (aliases and sprite parts followed), or legacy guids
    const auto resolve = [&db](const std::string& reference) {
        const auto manifest = db.manifest_snapshot();
        return resolve_manifest_ref(*manifest, reference);
    };
    ProjectTextureLoaders loaders;
    // The image in its import setting's colour space (the property decides without one).
    loaders.load = [&db, resolve](const std::string& reference, assets::Image& img) {
        if (model_texture(db, reference, nullptr)) {
            // a texture of a model the build lacks warns once in assets::load_model_texture
            std::string merr;
            return assets::load_model_texture(db, reference, img, merr);
        }
        const std::string path = resolve(reference);
        std::string ierr;
        if (path.empty() || path.ends_with(".texture") || !assets::read_texture_pixels(db, path, img, ierr)) return false;
        const auto manifest = db.manifest_snapshot();
        if (const assets::ManifestEntry* me = manifest->find_path(path)) apply_texture_settings(img, me->settings);
        return true;
    };
    // texture files (.texture: 2D, 3D and cube texels with their sampler state)
    loaders.load_asset = [&db, resolve](const std::string& reference, assets::TextureFile& out) {
        const std::string path = resolve(reference);
        return path.ends_with(".texture") && load_texture_file(platform::join(db.assets_dir(), path), out);
    };
    // the texture's mip settings, normal-map role, sampler state and Max Size from its import settings (manual chapter 10)
    loaders.load_import = [&db, renderer, resolve](const std::string& reference, MaterialTextureImport& out) {
        // a render texture's alias (found, but no texture of its own): the render texture's sampler state
        if (renderer != nullptr && renderer->textures().find(reference) != 0 && !renderer->textures().texture(reference).valid()) { out.sampler = renderer->textures().sampler_settings(reference); return true; }
        // a model's map: the importer's defaults, a normal map in the normal role, and the image file's own settings when it is a texture asset
        if (assets::ModelTextureRole role{}; model_texture(db, reference, &role)) {
            const bool normal = role == assets::ModelTextureRole::Normal;
            const std::string file = assets::model_texture_file(db, reference);
            const auto manifest = db.manifest_snapshot();
            const assets::ManifestEntry* me = file.empty() ? nullptr : manifest->find_path(file);
            if (me != nullptr) (void)texture_import_from_settings(assets::texture_effective_settings(&me->settings), out);
            out.normal_map = normal;
            return true;
        }
        const std::string path = resolve(reference);
        if (path.ends_with(".texture")) return texture_file_import(platform::join(db.assets_dir(), path), out);
        const auto manifest = db.manifest_snapshot();
        const assets::ManifestEntry* me = manifest->find_path(path);
        return me != nullptr && texture_import_from_settings(assets::texture_effective_settings(&me->settings), out);
    };
    return loaders;
}
}  // namespace

ProjectTextureLoaders project_texture_loaders(assets::Database& db, Renderer& renderer) { return texture_loaders(db, &renderer); }
ProjectTextureLoaders project_texture_loaders(assets::Database& db) { return texture_loaders(db, nullptr); }

std::unique_ptr<ProjectDiffusion> read_project_diffusion(const assets::Database& db, const assets::Manifest& manifest, MaterialAsset& material, std::string_view label) {
    if (!material.surface.skin || material.surface.diffusion_profile.empty()) return {};
    auto file = std::make_unique<ProjectDiffusion>();
    file->reference = schema::intern_text(material.surface.diffusion_profile);
    file->path = resolve_manifest_ref(manifest, file->reference);
    if (!file->path.empty()) file->path = db.canonical_path(file->path);
    std::string text, error, full;
    core::json::Value value;
    core::json::ParseError parse;
    if (file->path.empty()) error = "not in the asset manifest";
    else if (!file->path.ends_with(".diffusion.json")) error = "expected a .diffusion.json file";
    else if (db.file(file->path, full, error)) {
        if (!platform::read_text(full, text)) error = platform::exists(full) ? "cannot read file" : "file is missing";
        else if (!core::json::parse(text, value, parse)) error = parse.message;
        else if (file->profile.from_json(value, error)) {
            file->loaded = true;
            if (const auto* entry = manifest.find_path(file->path)) file->id = entry->id;
            return file;
        }
    }
    core::emit(core::Severity::Warning, "renderer", "material " + std::string(label) + ": diffusion profile " +
               (file->path.empty() ? file->reference : file->path) + ": " + error + ". Using the built-in skin profile.");
    material.surface.diffusion_profile = {};
    return file;
}

void ProjectDiffusion::bind(Renderer& renderer) const {
    if (!loaded) return;
    auto& store = renderer.materials();
    store.bind_diffusion_profile(path, profile, &renderer.textures());
    if (id.valid()) store.bind_diffusion_profile_alias(id.str(), path);
    store.bind_diffusion_profile_alias(reference, path);
}

namespace {

// Whether a texture reference resolves in the project without reading or decoding image bytes.
MaterialTextureResolver project_texture_resolver(assets::Database& db, Renderer& renderer) {
    return [&db, &renderer](const std::string& reference) -> bool {
        if (reference.empty()) return false;
        if (reference == "builtin:Default-Particle") return true;
        if (renderer.textures().find(reference) != 0) return true;
        if (model_texture(db, reference, nullptr)) return true;
        const auto manifest = db.manifest_snapshot();
        const std::string path = resolve_manifest_ref(*manifest, reference);
        if (path.empty()) return false;
        if (db.derivations().read_only()) return manifest->find_path(path) != nullptr || db.find_path(path) != nullptr;
        return platform::exists(platform::join(db.assets_dir(), path));
    };
}

std::string material_hex_key(std::uint64_t id) {
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    return std::string(hex);
}

bool parse_material_hex_key(std::string_view text, std::string& canonical) {
    if (text.size() != 16) return false;
    std::uint64_t v = 0;
    for (const char ch : text) {
        std::uint64_t d = 0;
        if (ch >= '0' && ch <= '9') d = static_cast<std::uint64_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = 10u + static_cast<std::uint64_t>(ch - 'a');
        else if (ch >= 'A' && ch <= 'F') d = 10u + static_cast<std::uint64_t>(ch - 'A');
        else return false;
        v = (v << 4) | d;
    }
    if (v == 0 || core::is_script_local_id(v)) return false;
    canonical = material_hex_key(v);
    return true;
}

void collect_document_flipped_into(const scene::Document& doc, const scene::PrefabLoader& prefabs, std::set<std::string, std::less<>>& out) {
    bool has_prefab = false;
    for (const scene::LocalId id : doc.all()) {
        if (const scene::Entity* e = doc.find(id); e != nullptr && e->prefab != nullptr) { has_prefab = true; break; }
    }
    scene::Document expanded;
    const scene::Document* active = &doc;
    if (has_prefab) {
        std::vector<scene::Issue> issues;
        (void)scene::expand_prefabs(doc, prefabs, expanded, issues);
        active = &expanded;
    }
    auto add_ref = [&](const core::json::Value* v) {
        if (v == nullptr) return;
        if (v->type() == core::json::Type::String) {
            std::string key;
            if (parse_material_hex_key(v->as_string(), key)) out.insert(std::move(key));
        } else if (v->type() == core::json::Type::Array) {
            for (const core::json::Value& elem : v->as_array()) {
                std::string key;
                if (elem.type() == core::json::Type::String && parse_material_hex_key(elem.as_string(), key)) out.insert(std::move(key));
            }
        }
    };
    for (const scene::LocalId id : active->all()) {
        const scene::Entity* e = active->find(id);
        if (e == nullptr) continue;
        const auto mr = e->components.find("MeshRenderer");
        const auto cc = e->components.find("CsgCombine");
        const auto cb = e->components.find("CsgBody");
        if (mr == e->components.end() && cc == e->components.end() && cb == e->components.end()) continue;
        if (mat4_det3x3(scene::document_world_matrix(*active, id)) >= 0.0f) continue;
        if (mr != e->components.end()) {
            add_ref(mr->second.find("material"));
            add_ref(mr->second.find("materials"));
        }
        if (cc != e->components.end()) add_ref(cc->second.find("materials"));
        if (cb != e->components.end()) {
            add_ref(cb->second.find("material"));
            add_ref(cb->second.find("interior_material"));
        }
    }
}

void collect_settings_flipped_into(const core::json::Value& settings, std::set<std::string, std::less<>>& out) {
    if (settings.type() != core::json::Type::Object) return;
    const core::json::Value* build = settings.find("build");
    if (build == nullptr || build->type() != core::json::Type::Object) return;
    const core::json::Value* census = build->find("shader_census");
    if (census == nullptr || census->type() != core::json::Type::Object) return;
    const core::json::Value* list = census->find("flipped_materials");
    if (list == nullptr || list->type() != core::json::Type::Array) return;
    for (const core::json::Value& item : list->as_array()) {
        std::string key;
        if (item.type() == core::json::Type::String && parse_material_hex_key(item.as_string(), key)) out.insert(std::move(key));
    }
}

// Picks the best world index among client.jageworld, world.jageworld (equal mtime prefers world.jageworld), and mounted streaming/<world>/world.jageworld.
bool read_best_world_index(const scene::Project& project, std::string_view world, bool prefer_v6, streaming::WorldIndex& out, std::string& chosen_path, std::string& error, bool& found) {
    found = false;
    chosen_path.clear();
    std::string world_path, client_path, ierr;
    if (!streaming::default_index_path(project, world, world_path, ierr)) { error = ierr; return false; }
    (void)streaming::streaming_cache_path(project, world, "client.jageworld", client_path, ierr);
    std::vector<std::string> candidates;
    const bool has_world = !world_path.empty() && platform::exists(world_path);
    const bool has_client = !client_path.empty() && platform::exists(client_path);
    if (has_world && has_client) {
        platform::FileInfo wi{}, ci{};
        const bool ws = platform::stat(world_path, wi), cs = platform::stat(client_path, ci);
        if (cs && (!ws || ci.modified_ns > wi.modified_ns)) { candidates.push_back(client_path); candidates.push_back(world_path); }
        else { candidates.push_back(world_path); candidates.push_back(client_path); }
    } else if (has_world) {
        candidates.push_back(world_path);
    } else if (has_client) {
        candidates.push_back(client_path);
    } else if (project.resolved_root() != nullptr) {
        std::string mounted, merr;
        if (project.resolved_root()->inside("streaming/" + std::string(world) + "/world.jageworld", mounted, merr) && platform::exists(mounted)) candidates.push_back(mounted);
    }
    if (candidates.empty()) return true;
    found = true;
    streaming::WorldIndex fallback_index;
    std::string fallback_path, first_error;
    for (const std::string& p : candidates) {
        streaming::WorldIndex idx;
        std::string werr;
        if (!streaming::WorldIndex::read(p, idx, werr)) {
            if (first_error.empty()) { first_error = werr; chosen_path = p; }
            continue;
        }
        if (!prefer_v6 || idx.version() >= streaming::kIndexVersionFlippedMaterials) {
            out = std::move(idx);
            chosen_path = p;
            return true;
        }
        if (fallback_path.empty()) { fallback_index = std::move(idx); fallback_path = p; }
    }
    if (!fallback_path.empty()) { out = std::move(fallback_index); chosen_path = fallback_path; return true; }
    error = first_error;
    return false;
}

}  // namespace

namespace {
struct SinkEntry {
    DocumentAssetSink sink = nullptr;
    DocumentSinkBeside beside;
};
std::vector<SinkEntry>& sink_list() {
    static std::vector<SinkEntry> list;
    return list;
}
}  // namespace

void register_document_asset_sink(DocumentAssetSink sink, DocumentSinkBeside beside) {
    auto& list = sink_list();
    if (std::none_of(list.begin(), list.end(), [&](const SinkEntry& s) { return s.sink == sink; })) list.push_back({sink, beside});
}

std::vector<DocumentSinkBeside> document_sinks_beside() {
    std::vector<DocumentSinkBeside> out;
    for (const SinkEntry& s : sink_list()) if (s.beside.read != nullptr) out.push_back(s.beside);
    return out;
}

std::shared_ptr<scene::Document> extra_document(const scene::Document& src, bool shapes, bool sinks) {
    struct Own { std::string_view component; std::array<const char*, 2> fields; };  // without a field it always counts
    static constexpr Own kOwn[] = {{"Camera", {"target_texture"}}, {"Volume", {"profile"}}, {"EnvironmentRegion", {"profile"}}, {"ReflectionProbe", {"baked_texture", "custom_cubemap"}},
                                   {"ParticleShape", {"mesh"}}, {"CsgBody", {"source"}}, {"Light", {"cookie", "profile"}}, {"Cloth", {}}, {"Impostor", {}}};
    const std::vector<DocumentSinkBeside> beside = sinks ? document_sinks_beside() : std::vector<DocumentSinkBeside>{};
    std::unordered_map<std::string_view, bool> sunk;
    const auto wanted = [&](std::string_view type, const core::json::Value& value) {
        for (const Own& own : kOwn) {
            if (own.component != type) continue;
            if (own.fields[0] == nullptr) return true;
            if ((type == "ParticleShape" || type == "CsgBody") && !shapes) return false;
            if (type == "CsgBody") {
                const core::json::Value* source = value.find("source");
                const core::json::Value* kind = source != nullptr && source->type() == core::json::Type::Object ? source->find("kind") : nullptr;
                return kind != nullptr && kind->type() == core::json::Type::String && kind->as_string() == "Mesh";
            }
            return std::any_of(own.fields.begin(), own.fields.end(), [&](const char* field) {
                const core::json::Value* ref = field != nullptr ? value.find(field) : nullptr;
                return ref != nullptr && ref->type() == core::json::Type::String && !ref->as_string().empty();
            });
        }
        const auto [it, fresh] = sunk.try_emplace(type, false);
        if (fresh) it->second = std::any_of(beside.begin(), beside.end(), [&](const DocumentSinkBeside& s) { return s.names != nullptr && s.names(type); });
        return it->second;
    };
    auto dst = std::make_shared<scene::Document>();
    dst->set_name(src.name());
    const std::vector<scene::LocalId> all = src.all();
    // the impostor of a whole LOD group reads the renderers below it: then every entity goes along, where it stands and under its id
    const bool whole = std::ranges::any_of(all, [&](const scene::LocalId id) { const scene::Entity* e = src.find(id); return e != nullptr && e->components.contains("LodGroup") && e->components.contains("Impostor"); });
    for (const scene::LocalId lid : all) {
        const scene::Entity* e = src.find(lid);
        if (e == nullptr) continue;
        scene::Entity* out = whole ? &dst->create(e->name, e->parent, e->id, e->stable) : nullptr;
        if (whole)
            for (const char* type : {"Transform", "AffineTransform", "Enabled", "LodGroup", "LodMember", "MeshRenderer", "SkinnedMesh", "MaterialOverride"})
                if (const auto it = e->components.find(type); it != e->components.end()) out->components[type] = it->second;
        for (const auto& [type, value] : e->components) {
            if (!wanted(type, value)) continue;
            if (out == nullptr) out = &dst->create(e->name, scene::LocalId{}, e->id, e->stable);
            out->components[type] = value;
        }
        if (out != nullptr && (out->components.contains("Impostor") || out->components.contains("Cloth")))
            if (const auto mr = e->components.find("MeshRenderer"); mr != e->components.end()) out->components["MeshRenderer"] = mr->second;
    }
    return dst;
}

bool bind_project_assets(Renderer& renderer, const scene::Project& project, const scene::Document& doc, std::string& error, const RenderSettings* settings, Renderer::AssetOwner owner, assets::AssetRequester requester, BindReads reads, DrawBindings* draws) {
    assets::Database db(project.resolved_root());
    if (!db.open()) {
        error = "asset database did not open";
        if (draws) draws->missing.push_back(error);
        return false;
    }
    return bind_project_assets(renderer, project, db, doc, error, settings, owner, requester, reads, draws);
}

static std::string unknown_world_material(const std::string& world, const std::string& key) {
    return "shader census: world " + world + " names unknown material " + key + ", using the default Lit material";
}

bool bind_material_assets(Renderer& renderer, scene::Project& project, std::string& error, std::string_view profile_name, const scene::LeftOutFiles& left_out, bool only_reads) {
    detail::MaterialSteps steps;
    const auto leaves_out = [&](std::string_view asset) { return !left_out.empty() && left_out.has("assets/" + std::string(asset)); };
    assets::Database db(project.resolved_root());
    if (only_reads) db.only_reads();
    if (!db.open()) { error = "asset database did not open"; return false; }
    db.ensure_indexed();
    auto graph_uses_terrain_surface = [](const shadergraph::Graph& g) {
        for (const shadergraph::Node& n : g.nodes) if (n.kind == "TerrainSurface") return true;
        return false;
    };
    auto client_setting = [&](std::string_view key) -> const core::json::Value* {
        auto lookup = [&](const core::json::Value& obj) -> const core::json::Value* {
            const core::json::Value* st = obj.find("streaming");
            if (st == nullptr || st->type() != core::json::Type::Object) return nullptr;
            const core::json::Value* cl = st->find("client");
            return cl != nullptr && cl->type() == core::json::Type::Object ? cl->find(key) : nullptr;
        };
        if (!profile_name.empty()) {
            for (const scene::Profile& p : project.profiles())
                if (p.name == profile_name) if (const core::json::Value* v = lookup(p.settings)) return v;
        }
        return lookup(project.settings());
    };
    auto read_json_string_field = [](const std::string& path, std::string_view field) -> std::string {
        std::string text;
        core::json::Value doc;
        core::json::ParseError pe;
        if (!platform::read_text(path, text) || !core::json::parse(text, doc, pe) || doc.type() != core::json::Type::Object) return {};
        const core::json::Value* v = doc.find(field);
        return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
    };
    // a layer table's forms past the plain one: stochastic sampling's cells and the mask maps (chapter 42, "Material")
    auto terrain_table_bits = [](const std::string& path) -> std::uint32_t {
        std::string text;
        core::json::Value doc;
        core::json::ParseError pe;
        if (path.empty() || !platform::read_text(path, text) || !core::json::parse(text, doc, pe) || doc.type() != core::json::Type::Object) return 0u;
        std::uint32_t bits = 0;
        const core::json::Value* st = doc.find("stochastic");
        const core::json::Value* on = st != nullptr && st->type() == core::json::Type::Object ? st->find("enabled") : nullptr;
        if (on != nullptr && on->type() == core::json::Type::Bool && on->as_bool()) bits |= kLitStochastic;
        const core::json::Value* masks = doc.find("masks");
        if (masks != nullptr && masks->type() == core::json::Type::Bool && masks->as_bool()) bits |= kLitTerrainMasks;
        if (const core::json::Value* layers = doc.find("layers"); layers != nullptr && layers->type() == core::json::Type::Array)
            for (const core::json::Value& l : layers->as_array()) if (l.type() == core::json::Type::Object && l.find("mask") != nullptr) bits |= kLitTerrainMasks;
        return bits;
    };
    // whether a layer of the table stands out of the ground (manual 42, "Relief")
    const auto terrain_table_relief = [](const std::string& path) {
        std::string text;
        core::json::Value doc;
        core::json::ParseError pe;
        if (path.empty() || !platform::read_text(path, text) || !core::json::parse(text, doc, pe) || doc.type() != core::json::Type::Object) return false;
        const core::json::Value* layers = doc.find("layers");
        if (layers == nullptr || layers->type() != core::json::Type::Array) return false;
        return std::any_of(layers->as_array().begin(), layers->as_array().end(), [](const core::json::Value& l) {
            const core::json::Value* depth = l.type() == core::json::Type::Object ? l.find("depth") : nullptr;
            return depth != nullptr && depth->is_number() && depth->as_double() > 0;
        });
    };
    // every volume profile, a later scene's too: the census asks the forms its effects read
    const auto bind_profile = [&](assets::AssetId id, const std::string& path) {
        if (leaves_out(path)) return;
        std::string text, perr_text;
        core::json::Value v;
        core::json::ParseError perr;
        VolumeProfile profile;
        if (path.ends_with(".volume.json") || path.ends_with(".diffusion.json")) steps.next("profile", path);
        if (path.ends_with(".volume.json") && platform::read_text(platform::join(db.assets_dir(), path), text) && core::json::parse(text, v, perr) && profile.from_json(v, perr_text)) renderer.volumes().bind_profile(id.value, profile);
        if (path.ends_with(".diffusion.json") && platform::read_text(platform::join(db.assets_dir(), path), text) && core::json::parse(text, v, perr)) {
            DiffusionProfile dp;
            if (dp.from_json(v, perr_text)) {
                renderer.materials().bind_diffusion_profile(path, dp, &renderer.textures());
                renderer.materials().bind_diffusion_profile_alias(id.str(), path);
            }
        }
    };
    const auto manifest = db.manifest_snapshot();
    for (const assets::AssetRecord& rec : db.records()) bind_profile(rec.id, rec.path);
    for (const assets::ManifestEntry& e : manifest->entries()) if (db.find(e.id) == nullptr) bind_profile(e.id, e.path);

    const ProjectTextureLoaders loaders = project_texture_loaders(db, renderer);
    const MaterialTextureResolver resolves = project_texture_resolver(db, renderer);
    const MaterialTextureLoader no_load{};
    const auto census_guids = std::make_shared<const GraphGuidMap>(graph_guid_map(*manifest, db.assets_dir()));
    std::set<std::string, std::less<>> seen_graphs;
    std::vector<assets::AssetRecord> standalone_graphs;

    const auto bind_plain_census = [&](std::uint64_t matid, const std::string& key, const MaterialAsset& asset) -> std::uint32_t {
        if (asset.family() == MaterialFamily::Skybox || asset.family() == MaterialFamily::Decal) return 0xFFFFFFFFu;
        if (renderer.materials().find(key) == 0xFFFFFFFFu) {
            std::vector<std::string> issues;
            (void)add_material_asset(renderer.materials(), renderer.textures(), key, asset, no_load, issues, {}, loaders.load_import, {}, false, resolves, true);
            renderer.bind_material_asset(matid, key, asset);
            for (const auto& [property, reference] : asset.textures) renderer.textures().set_sampler_settings(reference, imported_sampler(reference, loaders.load_import));
        }
        const std::uint32_t mi = renderer.materials().find(key);
        if (mi != 0xFFFFFFFFu) renderer.bind_material(matid, mi);
        return mi;
    };
    const auto terrain_graph = [&](const std::string& base_key, const core::json::Value& v, const GpuMaterial& m, std::string& reason) {
        for (const bool holes : {false, true}) {
            const std::string key = base_key + (holes ? "-holes" : "");
            if (renderer.materials().find(key) != 0xFFFFFFFFu) continue;
            const auto domain = holes ? shadergraph::ShaderDomain::TerrainHoles : shadergraph::ShaderDomain::Terrain;
            std::uint32_t idx = 0;
            if (!load_terrain_graph_material(renderer.materials(), renderer.textures(), key, v, db.assets_dir(), no_load, domain, m, {}, idx, reason, {}, census_guids))
                return false;
        }
        return true;
    };
    const auto bind_graph_census = [&](std::uint64_t matid, const std::string& key, const core::json::Value& v) -> std::uint32_t {
        if (const core::json::Value* graph_ref = v.find("graph"); graph_ref != nullptr && graph_ref->type() == core::json::Type::String) {
            shadergraph::Graph probe;
            std::string perr;
            if (shadergraph::load_graph(db.checked_file(graph_ref->as_string()), probe, perr) && graph_uses_terrain_surface(probe)) return 0xFFFFFFFFu;
            const auto* properties = v.find("properties");
            if (!properties || shadergraph::material_keywords(probe, *properties) == shadergraph::material_keywords(probe, {}))
                seen_graphs.insert(graph_ref->as_string());
        }
        if (renderer.materials().find(key) == 0xFFFFFFFFu) {
            std::vector<std::string> issues;
            GraphMaterialLayout layout;
            const std::uint32_t gidx = load_graph_material(renderer.materials(), renderer.textures(), key, v, db.assets_dir(), no_load, issues, {}, &layout, {}, MaterialStore::kAnyWindow, {}, census_guids);
            auto source = std::make_shared<GraphMaterialSource>();
            source->assets_dir = db.assets_dir();
            source->guids = census_guids;
            const core::json::Value* graph_ref = v.find("graph");
            std::string gerr;
            if (graph_ref != nullptr && graph_ref->type() == core::json::Type::String && source->load(db.checked_file(graph_ref->as_string()), gerr))
                renderer.bind_graph_material_asset(matid, std::move(source), v, key, gidx, std::move(layout));
        }
        const std::uint32_t mi = renderer.materials().find(key);
        if (mi != 0xFFFFFFFFu) renderer.bind_material(matid, mi);
        return mi;
    };

    // 1. Every .material.json and graph material asset (CPU-only: 0 GPU textures uploaded)
    detail::visit_material_json(db.records(), steps, [&](const assets::AssetRecord& rec) {
        if (leaves_out(rec.path)) return;
        if (rec.path.ends_with(".shadergraph.json")) { standalone_graphs.push_back(rec); return; }
        std::string text, merr;
        core::json::Value v;
        core::json::ParseError perr;
        if (!platform::read_text(platform::join(db.assets_dir(), rec.path), text) || !core::json::parse(text, v, perr)) return;
        const MaterialJsonKind kind = material_json_kind(v);
        std::uint32_t material = 0xFFFFFFFFu;
        if (kind == MaterialJsonKind::Graph) {
            material = bind_graph_census(rec.id.value, material_hex_key(rec.id.value), v);
        } else if (kind == MaterialJsonKind::Plain) {
            MaterialAsset asset;
            if (asset.from_json(v, merr)) material = bind_plain_census(rec.id.value, material_hex_key(rec.id.value), asset);
        }
        if (material != 0xFFFFFFFFu) renderer.set_census_material_file(material, rec.path);
    });

    // 2. Every model material:* sub-asset (CPU-only: 0 GPU textures uploaded)
    for (const assets::AssetRecord& rec : db.records()) {
        if (leaves_out(rec.path)) continue;
        for (const assets::SubAsset& sub : rec.subassets) {
            if (!sub.name.starts_with("material:")) continue;
            steps.next("model", rec.path);
            const std::string key = material_hex_key(sub.id.value);
            std::uint32_t material = renderer.materials().find(key);
            if (material == 0xFFFFFFFFu) {
                assets::ModelMaterial mm;
                std::string merr;
                if (!assets::load_model_material(db, sub.id, mm, merr)) continue;
                material = bind_plain_census(sub.id.value, key, MaterialAsset::from_model_material(mm.material, mm.model_path));
            }
            if (material != 0xFFFFFFFFu) renderer.set_census_material_file(material, rec.path);
        }
    }

    // 3. Each shipped graph whose default keywords no material has bound
    for (const assets::AssetRecord& rec : standalone_graphs) {
        if (seen_graphs.contains(rec.path)) continue;
        steps.next("graph", rec.path);
        shadergraph::Graph probe;
        std::string perr;
        const bool terrain = shadergraph::load_graph(db.checked_file(rec.path), probe, perr) && graph_uses_terrain_surface(probe);
        core::json::Object synthetic;
        synthetic.emplace_back("shader", core::json::Value("ShaderGraph"));
        synthetic.emplace_back("graph", core::json::Value(rec.path));
        synthetic.emplace_back("properties", core::json::Value(core::json::Object{}));
        const core::json::Value v(std::move(synthetic));
        const std::string key = "census-graph:" + material_hex_key(rec.id.value);
        if (terrain) {
            if (!terrain_graph(key, v, {}, perr))
                core::emit(core::Severity::Warning, "renderer", "shader census: skipping standalone terrain graph " + rec.path + ": " + perr);
        } else if (renderer.materials().find(key) == 0xFFFFFFFFu) {
            std::vector<std::string> issues;
            (void)load_graph_material(renderer.materials(), renderer.textures(), key, v, db.assets_dir(), no_load, issues, {}, nullptr, {}, MaterialStore::kAnyWindow, {}, census_guids);
        }
    }

    // 4. Every world document's index: Section::Materials (material, layout_hash) pairs, HLOD and CDLOD terrain flags
    std::map<std::uint64_t, std::vector<std::uint32_t>> world_layouts;
    for (const scene::DocumentEntry& doc_entry : project.documents()) {
        if (doc_entry.kind != "world") continue;
        steps.next("world", doc_entry.name);
        streaming::WorldIndex index;
        std::string index_path, werr;
        bool found = false;
        if (!read_best_world_index(project, doc_entry.name, false, index, index_path, werr, found)) {
            error = "world " + doc_entry.name + " index " + index_path + " did not read: " + werr + "; \"jage streaming index\" writes it again";
            return false;
        }
        if (!found) continue;
        if (index.version() < streaming::kIndexVersionMaterials || !index.has_materials()) {
            error = "world " + doc_entry.name + " index " + index_path + " is version " + std::to_string(index.version()) +
                    ", version " + std::to_string(streaming::kIndexVersionMaterials) + " with section 7 (Materials) is required for shader census (rebuild with jage streaming index)";
            return false;
        }
        for (const streaming::MaterialUse& u : index.materials()) {
            steps.next("layout", doc_entry.name);
            const std::uint32_t store_layout = renderer.meshes().resolve_layout_hash(u.layout_hash);
            if (store_layout == 0xFFFFFFFFu) {
                error = "world " + doc_entry.name + " index " + index_path + " names unknown vertex layout hash " + material_hex_key(u.layout_hash);
                return false;
            }
            auto [it, first] = world_layouts.try_emplace(u.material_id);
            it->second.push_back(store_layout);
            if (!first) continue;
            const std::string key = material_hex_key(u.material_id);
            if (renderer.materials().find(key) != 0xFFFFFFFFu) continue;
            const assets::AssetId id{u.material_id};
            if (db.find(id) || db.find_subasset_owner(id)) continue;
            core::emit(core::Severity::Warning, "renderer", unknown_world_material(doc_entry.name, key));
            renderer.bind_material(u.material_id, renderer.materials().default_material());
        }
        if (index.has_hlod() && renderer.materials().find("jage/hlod-proxy") == 0xFFFFFFFFu) {
            GpuMaterial m;
            m.smoothness = 0.5f;
            (void)renderer.materials().add("jage/hlod-proxy", m, kHlodShader, false, false);
        }
        if (index.has_terrain_cdlod()) {
            const std::string prebaked = platform::join(std::string(platform::parent_path(index_path)), "terrain.layers.json");
            std::string table;
            if (const core::json::Value* tl = client_setting("terrain_layers"); tl != nullptr && tl->type() == core::json::Type::String && !tl->as_string().empty())
                table = platform::join(std::string(project.folder()), tl->as_string());
            // the plain form, the table's, and each with one of the two left out, as a tier without masks or cells draws it
            const std::uint32_t bits = terrain_table_bits(prebaked) | terrain_table_bits(table);
            std::vector<std::uint32_t> forms{0u};
            for (const std::uint32_t f : {bits, bits & ~static_cast<std::uint32_t>(kLitTerrainMasks), bits & ~static_cast<std::uint32_t>(kLitStochastic)})
                if (std::find(forms.begin(), forms.end(), f) == forms.end()) forms.push_back(f);
            // near the camera every form lies flat with its patches and joins, and the masks' forms draw the relief as well
            const bool relief = (terrain_table_relief(prebaked) || terrain_table_relief(table)) && renderer.device().capabilities().binding != rhi::BindingModel::TextureSlots && !renderer.low_profile();
            if (relief)
                for (std::size_t k = 0, plain = forms.size(); k < plain; ++k)
                    for (const std::uint32_t f : {static_cast<std::uint32_t>(kLitTerrainRelief), static_cast<std::uint32_t>(kLitTerrainRelief | kLitTerrainReliefFlat)})
                        if ((f & kLitTerrainReliefFlat) != 0 || (forms[k] & kLitTerrainMasks) != 0) forms.push_back(forms[k] | f);
            GpuMaterial m;
            for (const std::uint32_t f : forms) {
                m.variant = f;
                const std::string suffix = f == 0u ? std::string() : "-" + std::to_string(f);
                if (renderer.materials().find("jage/census-terrain" + suffix) == 0xFFFFFFFFu)
                    (void)renderer.materials().add("jage/census-terrain" + suffix, m, kTerrainShader, false, true);
                if (renderer.materials().find("jage/census-terrain-holes" + suffix) == 0xFFFFFFFFu)
                    (void)renderer.materials().add("jage/census-terrain-holes" + suffix, m, kTerrainHolesShader, false, true);
            }
            m.variant = 0u;
            std::string surface_mat;
            if (const core::json::Value* sm = client_setting("terrain_surface_material"); sm != nullptr && sm->type() == core::json::Type::String)
                surface_mat = sm->as_string();
            if (surface_mat.empty()) surface_mat = read_json_string_field(prebaked, "surface_material");
            if (surface_mat.empty() && !table.empty()) surface_mat = read_json_string_field(table, "surface_material");
            if (!surface_mat.empty()) {
                const std::string mpath = platform::is_absolute(surface_mat) ? surface_mat : platform::join(db.assets_dir(), surface_mat);
                std::string mtext;
                core::json::Value mv;
                core::json::ParseError mpe;
                if (!platform::read_text(mpath, mtext) || !core::json::parse(mtext, mv, mpe)) {
                    error = "terrain surface material " + surface_mat + " did not read";
                    return false;
                }
                const std::string first_key = renderer.materials().find("jage/census-terrain-graph") == 0xFFFFFFFFu ? std::string("jage/census-terrain-graph") : "jage/census-terrain-graph:" + surface_mat;
                // a surface graph keeps the masks behind a run-time branch: its forms are the plain one, the cells and the relief of both
                for (const std::uint32_t f : {0u, static_cast<std::uint32_t>(kLitStochastic), static_cast<std::uint32_t>(kLitTerrainRelief), static_cast<std::uint32_t>(kLitStochastic | kLitTerrainRelief), static_cast<std::uint32_t>(kLitTerrainRelief | kLitTerrainReliefFlat), static_cast<std::uint32_t>(kLitStochastic | kLitTerrainRelief | kLitTerrainReliefFlat)}) {
                    if (((f & kLitStochastic) != 0u && (bits & kLitStochastic) == 0u) || ((f & kLitTerrainRelief) != 0u && !relief)) continue;
                    m.variant = f;
                    const std::string base_key = first_key + ((f & kLitStochastic) != 0u ? "-cells" : "") + ((f & kLitTerrainRelief) != 0u ? "-relief" : "") + ((f & kLitTerrainReliefFlat) != 0u ? "-flat" : "");
                    if (!terrain_graph(base_key, mv, m, error)) return false;
                }
            }
        }
    }
    for (const auto& [matid, layouts] : world_layouts) {
        const std::uint32_t mi = renderer.materials().find(material_hex_key(matid));
        if (mi != 0xFFFFFFFFu) renderer.set_census_material_layouts(mi, layouts);
    }
    if (!renderer.census_flipped_read_only()) {
        scene::Project kept = project;
        left_out.take_from(kept);
        renderer.set_census_flipped_materials(collect_project_flipped_materials(kept, db, profile_name), false);
    }
    steps.finish();
    return true;
}

std::vector<std::string> world_index_flipped_materials(const streaming::WorldIndex& index) {
    std::set<std::string, std::less<>> out;
    for (const streaming::MaterialUse& u : index.flipped_materials()) {
        if (u.material_id != 0) out.insert(material_hex_key(u.material_id));
    }
    return std::vector<std::string>(out.begin(), out.end());
}

std::vector<std::string> collect_document_flipped_materials(scene::Project& project, const scene::Document& doc, const scene::PrefabLoader* prefabs) {
    std::set<std::string, std::less<>> out;
    scene::PrefabCache cache;
    collect_document_flipped_into(doc, prefabs != nullptr ? *prefabs : scene::project_prefab_loader(project, cache), out);
    return std::vector<std::string>(out.begin(), out.end());
}

std::vector<std::string> collect_project_flipped_materials(scene::Project& project, assets::Database& db, std::string_view profile_name, std::vector<std::string>* warnings, const std::function<bool()>& go_on) {
    std::set<std::string, std::less<>> out;
    scene::PrefabCache cache;
    for (const scene::DocumentEntry& doc_entry : project.documents()) {
        if (go_on && !go_on()) break;
        if (doc_entry.kind == "world") {
            streaming::WorldIndex index;
            std::string index_path, werr;
            bool found = false;
            if (read_best_world_index(project, doc_entry.name, true, index, index_path, werr, found) && found) {
                if (warnings != nullptr) {
                    std::uint64_t last = 0;
                    for (const streaming::MaterialUse& u : index.materials()) {
                        if (u.material_id == last) continue;
                        last = u.material_id;
                        const assets::AssetId id{last};
                        if (!db.find(id) && !db.find_subasset_owner(id))
                            warnings->push_back(unknown_world_material(doc_entry.name, material_hex_key(last)));
                    }
                }
                for (const streaming::MaterialUse& u : index.flipped_materials()) {
                    if (u.material_id == 0) continue;
                    out.insert(material_hex_key(u.material_id));
                    const assets::AssetId id{u.material_id};
                    if (!db.find(id) && !db.find_subasset_owner(id)) out.insert("$default");
                }
            }
            continue;
        }
        if (doc_entry.kind != "scene" && doc_entry.kind != "prefab") continue;
        scene::Document doc;
        std::vector<scene::Issue> issues;
        std::string derr, dir;
        if (project.below(project.folder(), doc_entry.path, dir, derr) && project.load_folder(dir, doc, issues, derr)) {
            const schema::ReadScope types("renderer");  // one document long: a changed definition waits for it
            collect_document_flipped_into(doc, scene::project_prefab_loader(project, cache), out);
        }
    }
    collect_settings_flipped_into(project.settings(), out);
    if (!profile_name.empty()) {
        for (const scene::Profile& p : project.profiles()) {
            if (p.name == profile_name) collect_settings_flipped_into(p.settings, out);
        }
    }
    return std::vector<std::string>(out.begin(), out.end());
}

namespace { std::atomic<bool> g_hold_flipped_scans{false}; }
void FlippedScan::hold_for_test(bool on) noexcept { g_hold_flipped_scans.store(on, std::memory_order_release); }

std::shared_ptr<FlippedScan> FlippedScan::start(std::string folder, std::string profile) {
    auto scan = std::make_shared<FlippedScan>();
    scan->folder_ = std::move(folder);
    scan->profile_ = std::move(profile);
    jobs::run(jobs::JobDesc{.name = "flipped-scan", .subsystem = "renderer", .fn = [scan] { scan->run(); }, .top_level = true, .background = true});
    return scan;
}

void FlippedScan::run() {
    const auto go_on = [this] {
        while (g_hold_flipped_scans.load(std::memory_order_acquire) && !stopped_.load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
        return !stopped_.load(std::memory_order_acquire);
    };
    scene::Project own;
    std::string why;
    if (go_on() && own.open(folder_, why)) {
        assets::Database db(own.resolved_root());
        if (db.open()) keys_ = collect_project_flipped_materials(own, db, profile_, nullptr, go_on);
    }
    done_.store(true, std::memory_order_release);
}

ShaderCensus shader_census_from_json(const core::json::Value& project_settings) {
    ShaderCensus out;
    out.temporal_unlocked = true;  // A player lock leaves the game's choice available.
    const core::json::Value* build = project_settings.type() == core::json::Type::Object ? project_settings.find("build") : nullptr;
    const core::json::Value* census = build != nullptr && build->type() == core::json::Type::Object ? build->find("shader_census") : nullptr;
    const core::json::Value* sets = census != nullptr && census->type() == core::json::Type::Object ? census->find("keywords") : nullptr;
    if (sets == nullptr || sets->type() != core::json::Type::Array) return out;
    for (const core::json::Value& set : sets->as_array()) {
        if (set.type() != core::json::Type::Array) continue;
        std::vector<std::string> names;
        for (const core::json::Value& k : set.as_array()) if (k.type() == core::json::Type::String) names.push_back(k.as_string());
        if (!names.empty()) out.keyword_sets.push_back(std::move(names));
    }
    return out;
}

const std::vector<CensusFacade>& census_facades() {
    static const std::vector<CensusFacade> facades{
        {"Particles", {"ParticleEmitter", "ParticleEffect", "ParticleRenderer", "TrailRenderer"}},
        {"CollisionDecals", {"ParticleCollisionDecal"}},
    };
    return facades;
}

namespace {
constexpr std::string_view kDynamicGiField = "dynamic_gi";  // Environment's; C# names it DynamicGi
// A folder of the scan and what the build calls its files: the part `below` of it is `as` in the game.
struct ScannedRoot { std::shared_ptr<const platform::ResolvedRoot> root; std::string below, as; };
// What the lights of a file need of a forward fragment (manual 15, "The light forms")
enum LightContent : std::uint8_t {
    kLamp = 1,               // it holds a light
    kLightEffects = 2,       // a planar probe, a cookie, a light profile, or code that switches traced reflections
    kSunShadow = 4,          // a directional light that throws a shadow, or code that can make one
    kDirectional = 8,        // a directional light without one
    kShadowsSwitched = 16,   // something switches a light's shadow
    // of code alone: a light can come from one file and be changed in another
    kLightNamed = 32,
    kShapeSet = 64,          // a member Cookie, or a member Profile that is assigned
    kShadowsSet = 128,       // a member Shadows that is assigned
};
struct ContentScan {
    const std::set<std::string, std::less<>>& names;
    std::set<std::string, std::less<>>& out;
    const scene::LeftOutFiles& left_out;
    std::vector<ScannedRoot> roots{};
    std::string unknown{};  // why the content is not known; empty: known
    bool camera_sky = false, camera_post = false;
    std::uint32_t camera_msaa = 0;  // 0: no camera found
    bool dynamic_gi = false;  // an Environment has it on, or something can switch it
    std::uint8_t lights = 0;  // LightContent of the file, then of all
    bool plain_scene = false;  // a document with a light and none of the light effects
    bool penumbra_switch = false;  // code can switch the variable penumbra
    std::vector<std::string> documents{};  // their folders
    std::set<std::string, std::less<>> read_folders{}, read_sources{};
    struct File { std::string path; bool source = false; };
    std::vector<File> files{};  // what the walk found, for read_components
    bool at_root = false;  // the walk's folder is a project's or a package's own: only there a folder is an output or a cache by its name
    void unknown_because(std::string why) { if (unknown.empty()) unknown = std::move(why); }
    [[nodiscard]] bool leaves_out(const std::string& path, bool directory) const {
        if (left_out.empty()) return false;
        return std::ranges::any_of(roots, [&](const ScannedRoot& r) {
            std::string relative, error;
            if (!r.root->relative_of(path, relative, error) || !relative.starts_with(r.below)) return false;
            return left_out.has(r.as + relative.substr(r.below.size()) + (directory ? "/" : ""));
        });
    }
    void hold(std::string_view name, const core::json::Value* body = nullptr) {
        if (const auto it = names.find(name); it != names.end()) out.insert(*it);
        if (name == schema::StructTraits<PlanarReflectionProbe>::name) lights |= kLightEffects;
        if (name != "Camera") return;
        using core::json::Type;
        if (body == nullptr || body->type() != Type::Object) {
            camera_sky = camera_post = true;
            camera_msaa = 8;
            return;
        }
        const auto* samples = body->find("msaa");
        camera_msaa = std::max(camera_msaa, samples != nullptr && samples->is_number() ? static_cast<std::uint32_t>(std::clamp<std::int64_t>(samples->as_int(), 1, 8)) : Camera{}.msaa);
        const auto* flags = body->find("clear_flags");
        if (flags == nullptr || flags->as_string() != "SolidColor") camera_sky = true;
        if (const auto* post = body->find("post_processing"); post && (post->type() != Type::Bool || post->as_bool())) camera_post = true;
        if (const auto* mode = body->find("exposure_mode"); mode && mode->as_string() != "Fixed" && mode->as_string() != "Physical") camera_post = true;
    }
};
// A Light as a file writes it, with what it leaves at its default
void light_into(const core::json::Value& light, ContentScan& scan) {
    using core::json::Type;
    const auto named = [&](const char* field) {
        const core::json::Value* ref = light.find(field);
        return ref != nullptr && (ref->type() != Type::String || ref->as_string().find_first_not_of('0') != std::string::npos);
    };
    const core::json::Value* const kind = light.find("kind");
    const core::json::Value* const shadows = light.find("shadows");
    const bool directional = kind != nullptr && (kind->type() != Type::String || kind->as_string() == "Directional");
    scan.lights |= kLamp;
    if (!directional && (named("cookie") || named("profile"))) scan.lights |= kLightEffects;
    if (directional) scan.lights |= shadows == nullptr || shadows->type() != Type::Bool || shadows->as_bool() ? kSunShadow : kDirectional;
}
// An override's key or an animated field's path
void light_path_into(std::string_view path, ContentScan& scan) {
    const auto field = [&](std::string_view name) { return path.size() > name.size() + 5 && path.ends_with(name) && path.substr(0, path.size() - name.size() - 1).ends_with("Light"); };
    if (field("cookie") || field("profile")) scan.lights |= kLightEffects;
    if (field("kind")) scan.lights |= kSunShadow;
    if (field("shadows")) scan.lights |= kShadowsSwitched;
}
// The census components a JSON file names: the keys of every "components" and "singletons" object, the component of every override key
// and field path ("Water.kind"), and every string that is a component's name (code can add a type by a name from data), at any depth.
void json_components_into(const core::json::Value& v, ContentScan& scan) {
    if (v.type() == core::json::Type::String) {
        scan.hold(v.as_string());
        light_path_into(v.as_string(), scan);
        if (v.as_string() == "Directional") scan.lights |= kSunShadow;  // a table code makes lights from
        scan.dynamic_gi = scan.dynamic_gi || v.as_string().ends_with(kDynamicGiField);  // an animated or overridden field's path
        return;
    }
    if (v.type() == core::json::Type::Array) {
        for (const core::json::Value& e : v.as_array()) json_components_into(e, scan);
        return;
    }
    if (v.type() != core::json::Type::Object) return;
    const core::json::Value* const own = v.find("components");
    const bool entity = own != nullptr && own->type() == core::json::Type::Object;
    for (const auto& [key, value] : v.as_object()) {
        scan.dynamic_gi = scan.dynamic_gi || (std::string_view(key).ends_with(kDynamicGiField) && (value.type() != core::json::Type::Bool || value.as_bool()));
        light_path_into(key, scan);
        if (key == "Light" && value.type() == core::json::Type::Object) { light_into(value, scan); continue; }
        if (entity && key == "name" && value.type() == core::json::Type::String) continue;  // a person's name for the entity, "Camera" on most cameras
        if (key == "components" && value.type() == core::json::Type::Object)
            for (const auto& [type, body] : value.as_object()) scan.hold(type, &body);
        if (key == "singletons" && value.type() == core::json::Type::Object)
            for (const auto& [type, body] : value.as_object()) scan.hold(type);
        if (key == "path" && value.type() == core::json::Type::String)
            if (const std::size_t dot = value.as_string().find('.'); dot != std::string::npos) scan.hold(std::string_view(value.as_string()).substr(0, dot));
        // a prefab instance's override adds the component its key names ("Water/kind")
        if (key == "overrides" && value.type() == core::json::Type::Object)
            for (const auto& [path, body] : value.as_object()) scan.hold(std::string_view(path).substr(0, path.find('/')));
        json_components_into(value, scan);
    }
}
// The census components a C# or C++ source names as identifiers, and those an engine facade it calls adds (Particles.Main adds ParticleEmitter).
void source_components_into(std::string_view text, ContentScan& scan) {
    const auto blanks = [&](std::size_t at) { while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) ++at; return at; };
    const auto word = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
    bool light = false, shape = false, shadows = false;
    std::size_t i = 0;
    while (i < text.size()) {
        if (!word(text[i])) { ++i; continue; }
        const std::size_t from = i;
        while (i < text.size() && word(text[i])) ++i;
        const std::string_view id = text.substr(from, i - from);
        scan.hold(id);
        scan.dynamic_gi = scan.dynamic_gi || id == kDynamicGiField || id == "DynamicGi";
        light = light || id == "Light";
        shape = shape || id == "Cookie" || id == "cookie" || id == "Profile" || id == "profile";
        shadows = shadows || id == "Shadows" || id == "shadows";
        if (from > 0 && text[from - 1] == '.') {
            const std::size_t next = blanks(i);
            const bool assigned = next < text.size() && ((text[next] == '=' && next + 1 < text.size() && text[next + 1] != '=') || (next == i && (text.substr(i).starts_with(".id") || text.substr(i).starts_with(".Id")) && i + 3 < text.size() && !word(text[i + 3])));
            if (id == "Cookie" || id == "cookie" || (assigned && (id == "Profile" || id == "profile"))) scan.lights |= kShapeSet;
            if (assigned && (id == "Shadows" || id == "shadows")) scan.lights |= kShadowsSet;
        }
        // a quality key that is not written out can be any
        if (id == "Quality" && text.substr(i).starts_with(".Set")) {
            const std::size_t call = blanks(i + 4);
            if (call < text.size() && text[call] == '(')
                if (const std::size_t key = blanks(call + 1); key < text.size() && text[key] != '"') { scan.penumbra_switch = true; scan.lights |= kLightEffects; }
        }
        // a kind that is no named one can be any
        if (id == "Directional" || (id == "LightKind" && i < text.size() && text[i] != '.' && text[i] != ':')) scan.lights |= kSunShadow;
        if (id == "ReflectionsTier") scan.lights |= kLightEffects;
        if (id == "CameraClearFlags" || id == "ClearFlags" || id == "ExposureMode" || id == "PostProcessing") scan.hold("Camera");
        for (const CensusFacade& f : census_facades())
            if (f.facade == id) for (const std::string_view c : f.components) scan.hold(c);
    }
    if ((light && shape) || text.contains("reflections.traced")) scan.lights |= kLightEffects;
    if (light && shadows) scan.lights |= kShadowsSwitched;
    if (light) scan.lights |= kLightNamed;
    scan.penumbra_switch = scan.penumbra_switch || text.contains("shadows.penumbra");
}
// Not the game's content: a build's layout at any depth (its runtime description or signed manifest), and by its name a cache or
// output folder directly in a project's or a package's folder; deeper, a folder of such a name is content as the asset database reads it.
bool output_folder(std::string_view name, const std::string& path, bool root) {
    if (root && (name == "cache" || name == "builds" || name == "bin" || name == "obj")) return true;
    return platform::exists(platform::join(path, "runtime.json")) || platform::exists(platform::join(path, "manifest.sig"));
}
void folder_components_into(const std::string& folder, ContentScan& scan, int depth) {
    const bool root = std::exchange(scan.at_root, false);
    std::vector<platform::FileInfo> entries;
    if (depth > 32) { scan.unknown_because("the folder " + folder + " lies deeper than 32 levels"); return; }
    if (!platform::list_directory(folder, entries)) { scan.unknown_because("the folder " + folder + " did not read"); return; }
    scan.read_folders.insert(platform::normalize(folder));
    for (const platform::FileInfo& e : entries) {
        const std::string path = platform::join(folder, e.name);
        if ((e.directory && (e.name.starts_with(".") || output_folder(e.name, path, root))) || scan.leaves_out(path, e.directory)) continue;
        if (e.link) { scan.unknown_because(path + " is a link"); continue; }
        if (e.directory) {
            folder_components_into(path, scan, depth + 1);
            continue;
        }
        const bool cs = e.name.ends_with(".cs") || e.name.ends_with(".cpp") || e.name.ends_with(".cc") || e.name.ends_with(".hpp") || e.name.ends_with(".h"), json = e.name.ends_with(".json");
        if (!cs && !json) continue;
        if (cs) scan.read_sources.insert(platform::canonical_path(path));
        scan.files.push_back({path, cs});
    }
}
void file_components_into(const ContentScan::File& file, ContentScan& scan) {
    std::string text;
    if (!platform::read_text(file.path, text)) { scan.unknown_because(file.path + " did not read"); return; }
    if (file.source) { source_components_into(text, scan); return; }
    core::json::Value v;
    core::json::ParseError pe;
    if (!core::json::parse(platform::without_utf8_bom(text), v, pe)) { scan.unknown_because(file.path + " does not parse as JSON"); return; }
    json_components_into(v, scan);
}
// The files the walk found, beside each other on the job system: a world of small files is 100,000 of them.
void read_components(ContentScan& scan) {
    constexpr std::size_t kPart = 32;
    struct Part {
        std::set<std::string, std::less<>> held;
        std::string unknown;
        bool camera_sky = false, camera_post = false;
        std::uint32_t camera_msaa = 0;
        bool dynamic_gi = false, penumbra_switch = false;
    };
    std::vector<std::uint8_t> lights(scan.files.size(), 0);
    std::vector<Part> parts((scan.files.size() + kPart - 1) / kPart);
    platform::CountedSteps steps("read the files the content scan needs", scan.files.size());
    const auto read = [&](std::size_t begin, std::size_t end) {
        for (std::size_t p = begin; p < end; ++p) {
            ContentScan one{scan.names, parts[p].held, scan.left_out};
            for (std::size_t i = p * kPart; i < std::min(scan.files.size(), (p + 1) * kPart); ++i) {
                one.lights = 0;
                file_components_into(scan.files[i], one);
                lights[i] = one.lights;
                steps.one_done();
            }
            parts[p].unknown = std::move(one.unknown);
            parts[p].camera_sky = one.camera_sky;
            parts[p].camera_post = one.camera_post;
            parts[p].camera_msaa = one.camera_msaa;
            parts[p].dynamic_gi = one.dynamic_gi;
            parts[p].penumbra_switch = one.penumbra_switch;
        }
    };
    if (!jobs::started() || parts.size() < 2) {
        read(0, parts.size());
    } else {
        const core::LoadWait wait("the scan of the project's content");
        jobs::Counter done;
        jobs::parallel_for({.name = "renderer.content-scan", .subsystem = "renderer", .count = parts.size(), .batch = 1, .fn = read, .signal = &done});
        jobs::wait(done);
    }
    // in the walk's order, so the reason named is the same one every time
    for (Part& p : parts) {
        scan.out.merge(p.held);
        if (!p.unknown.empty()) scan.unknown_because(std::move(p.unknown));
        scan.camera_sky = scan.camera_sky || p.camera_sky;
        scan.camera_post = scan.camera_post || p.camera_post;
        scan.camera_msaa = std::max(scan.camera_msaa, p.camera_msaa);
        scan.dynamic_gi = scan.dynamic_gi || p.dynamic_gi;
        scan.penumbra_switch = scan.penumbra_switch || p.penumbra_switch;
    }
    // a scene is a folder of files: its lights count together
    std::map<std::string_view, std::uint8_t> scenes;
    for (std::size_t i = 0; i < lights.size(); ++i) {
        scan.lights |= lights[i];
        if ((lights[i] & (kLamp | kLightEffects)) == 0 || scan.files[i].source) continue;
        const std::string path = platform::normalize(scan.files[i].path);
        for (const std::string& d : scan.documents) if (path.size() > d.size() && path.starts_with(d) && path[d.size()] == '/') scenes[d] |= lights[i];
    }
    scan.plain_scene = std::ranges::any_of(scenes, [](const auto& s) { return (s.second & (kLamp | kLightEffects)) == kLamp; });
}
// Whether `path` lies below one of `roots`.
bool below_a_root(const std::string& path, std::span<const std::string> roots) {
    return std::ranges::any_of(roots, [&](const std::string& root) { return !root.empty() && path.size() > root.size() && path.starts_with(root) && (root.back() == '/' || path[root.size()] == '/'); });
}
// One source the compiler was given: read unless the walk read it.
void compiled_source_into(const std::string& given, ContentScan& scan) {
    const std::string path = platform::canonical_path(given);
    if (!path.empty() && scan.leaves_out(path, false)) return;
    if (!path.empty() && !scan.read_sources.insert(path).second) return;
    std::string text;
    if (path.empty() || !platform::read_text(path, text)) { scan.unknown_because("the compiled source " + given + " did not read"); return; }
    source_components_into(text, scan);
}
void generated_sources_into(const std::string& folder, ContentScan& scan, int depth) {
    std::vector<platform::FileInfo> entries;
    if (depth > 32 || !platform::list_directory(folder, entries)) return;
    for (const platform::FileInfo& e : entries) {
        const std::string path = platform::join(folder, e.name);
        if (e.directory) generated_sources_into(path, scan, depth + 1);
        else if (e.name.ends_with(".cs")) compiled_source_into(path, scan);
    }
}
// What the compiler of the project's C# was given, from the compile lists its build left in cache/code/compile*: every source is read,
// and a referenced library that is neither the engine's, the toolchain's nor a listed project's makes the content unknown.
void compiled_code_into(const std::string& project, std::span<const std::string> engine_code_roots, ContentScan& scan) {
    const std::string code = platform::join(project, "cache/code");
    std::vector<platform::FileInfo> folders;
    if (!platform::list_directory(code, folders)) { scan.unknown_because("cache/code did not read"); return; }
    std::vector<std::string> roots;
    for (const std::string& r : engine_code_roots) roots.push_back(platform::normalize(platform::canonical_path(r)));
    std::vector<std::string> lists;
    std::set<std::string, std::less<>> projects;
    for (const platform::FileInfo& f : folders) {
        if (!f.directory || !f.name.starts_with("compile")) continue;
        std::vector<platform::FileInfo> files;
        const std::string dir = platform::join(code, f.name);
        if (!platform::list_directory(dir, files)) { scan.unknown_because("cache/code/" + f.name + " did not read"); return; }
        for (const platform::FileInfo& e : files) {
            if (e.directory || !e.name.ends_with(".inputs")) continue;
            std::string text;
            if (!platform::read_text(platform::join(dir, e.name), text)) { scan.unknown_because("the compile list " + e.name + " did not read"); return; }
            // a build that keeps no generator output compiled code the list does not name
            if (!("\n" + text).contains("\nemit true")) { scan.unknown_because("the compile list " + e.name + " keeps no generator output (EmitCompilerGeneratedFiles is not true)"); return; }
            lists.push_back(std::move(text));
        }
    }
    if (lists.empty()) { scan.unknown_because("the build of the project's C# left no compile list, so what it compiled is not known"); return; }
    const auto each_line = [&](const auto& visit) {
        for (const std::string& text : lists)
            for (std::size_t at = 0; at < text.size();) {
                const std::size_t end = std::min(text.find('\n', at), text.size());
                std::string_view line = std::string_view(text).substr(at, end - at);
                at = end + 1;
                if (line.ends_with('\r')) line.remove_suffix(1);
                const std::size_t space = line.find(' ');
                if (space != std::string_view::npos) visit(line.substr(0, space), line.substr(space + 1));
            }
    };
    each_line([&](std::string_view kind, std::string_view value) { if (std::string p = kind == "project" ? platform::canonical_path(value) : std::string(); !p.empty()) projects.insert(std::move(p)); });
    each_line([&](std::string_view kind, std::string_view value) {
        const std::size_t bar = value.find('|');
        const std::string first(value.substr(0, bar));
        if (kind == "compile" && first.ends_with(".cs")) compiled_source_into(first, scan);
        if (kind == "generated") generated_sources_into(first, scan, 0);
        if (kind != "reference") return;
        const std::string_view source = bar == std::string_view::npos ? std::string_view() : value.substr(bar + 1);
        if (!source.empty()) {
            if (!projects.contains(platform::canonical_path(source))) scan.unknown_because("the referenced project " + std::string(platform::file_name(source)) + " left no compile list");
        } else if (!below_a_root(platform::normalize(platform::canonical_path(first)), roots)) {
            scan.unknown_because("the project's C# references " + std::string(platform::file_name(first)) + ", a library without source");
        }
    });
}
}  // namespace

std::size_t census_every_scene(Renderer& renderer, const RenderSettings& settings, ShaderCensus census) {
    std::size_t stages = 0;
    const auto stopped = [&] { return stages != 0 && census.report != nullptr && census.report->next && !census.report->next(0); };
    // each scene asks the light form of what it holds, one whose sun is not loaded yet the leanest
    const auto every_form = [&] {
        ShaderCensus forms = census;
        stages += renderer.census(settings, forms);
        for (bool* const held : {&forms.light_effects, &forms.sun_shadow}) {
            if (!*held || stopped()) continue;
            *held = false;
            stages += renderer.census(settings, forms);
        }
    };
    every_form();
    if (!census.dynamic_gi || settings.dynamic_gi || settings.scene_clipmap == SceneClipmapTier::Off || stopped()) return stages;
    census.dynamic_gi = false;
    every_form();
    return stages;
}

void scan_census_content(scene::Project& project, ShaderCensus& census, const scene::LeftOutFiles& left_out, std::span<const std::string> assemblies,
                         std::span<const std::string> engine_code_roots, std::span<const std::string> modules) {
    census.content_known = false;
    census.content_unknown.clear();
    census.content_components.clear();
    const std::vector<std::string> listed = shader_census_components();
    const std::set<std::string, std::less<>> names(listed.begin(), listed.end());
    ContentScan scan{names, census.content_components, left_out};
    // native modules and prebuilt assemblies have no source here
    if (const core::json::Value* pl = project.settings().type() == core::json::Type::Object ? project.settings().find("player") : nullptr; pl != nullptr && pl->type() == core::json::Type::Object)
        for (const char* key : {"modules", "assemblies"})
            if (const core::json::Value* list = pl->find(key); list != nullptr && list->type() == core::json::Type::Array && !list->as_array().empty())
                scan.unknown_because("player." + std::string(key) + " names code without source");
    const std::string folder(project.folder());
    // code a run loads from outside the project's own compiled sources (cache/code) has no source the scan reads
    const std::string own_code = platform::normalize(platform::join(platform::absolute_path(folder), "cache/code")) + "/";
    bool own_assembly = false;
    // a native module's sources can lie anywhere and no list names them
    if (!modules.empty()) scan.unknown_because("the run loads the native module " + std::string(platform::file_name(modules.front())));
    for (const std::string& code : assemblies) {
        if (!platform::normalize(platform::absolute_path(code)).starts_with(own_code)) scan.unknown_because("the run loads " + std::string(platform::file_name(code)) + ", code without source in the project");
        else own_assembly = true;
    }
    for (const PreviewView& view : preview_views.all()) {
        if (platform::exists(platform::join(folder, std::string(view.census_input))) ||
            platform::exists(platform::join(platform::loose_data_path(), std::string(view.census_input))))
            scan.unknown_because("a linked preview builds its content at run time: " + std::string(view.name));
    }
    std::vector<assets::GamePackage> packages;
    std::string error;
    const bool resolved = assets::read_packages(folder, packages, error);
    if (project.resolved_root() != nullptr) scan.roots.push_back({project.resolved_root(), "", ""});
    for (const assets::GamePackage& p : packages) {
        auto root = std::make_shared<const platform::ResolvedRoot>(p.folder);
        std::string below, ignored;
        if (!p.assets.empty() && root->relative_of(p.assets, below, ignored)) scan.roots.push_back({std::move(root), below + "/", "assets/" + p.prefix + "/"});
    }
    scan.at_root = true;
    platform::progress_step("list the files the content scan reads");
    folder_components_into(folder, scan, 0);
    // the project's own assembly is what its compiler was given, which can lie outside the folders the walk reads
    if (own_assembly) compiled_code_into(folder, engine_code_roots, scan);
    // every document's folder is read, and each chunk folder of a world, whatever its name: one the walk left out is read here
    for (const scene::DocumentEntry& d : project.documents()) {
        const std::string doc = platform::normalize(platform::join(folder, d.path));
        if (!scan.leaves_out(doc, true)) scan.documents.push_back(doc);
        if (scan.leaves_out(doc, true)) continue;
        if (!scan.read_folders.contains(doc)) folder_components_into(doc, scan, 0);
        if (d.kind != "world") continue;
        const std::string chunks = platform::join(doc, "chunks");
        std::vector<platform::FileInfo> entries;
        if (!platform::exists(chunks)) continue;
        if (!platform::list_directory(chunks, entries)) { scan.unknown_because("the chunks of the world document " + d.name + " did not read"); continue; }
        for (const platform::FileInfo& e : entries) {
            const std::string chunk = platform::normalize(platform::join(chunks, e.name));
            if (scan.leaves_out(chunk, e.directory)) continue;
            if (e.link) { scan.unknown_because(chunk + " is a link"); continue; }
            if (e.directory && !scan.read_folders.contains(chunk)) folder_components_into(chunk, scan, 0);
        }
    }
    if (!resolved) {
        // without a resolved closure the rows with a path are still read; any other row leaves the content unknown
        std::string text;
        core::json::Value doc;
        core::json::ParseError pe;
        if (!platform::read_text(platform::join(folder, "project.json"), text) || !core::json::parse(platform::without_utf8_bom(text), doc, pe) || doc.type() != core::json::Type::Object) {
            scan.unknown_because("the packages did not read: " + error);
        } else {
            for (const char* rows : {"packages", "dependencies"}) {
                const core::json::Value* list = doc.find(rows);
                if (list == nullptr || list->type() != core::json::Type::Array) continue;
                for (const core::json::Value& row : list->as_array()) {
                    const core::json::Value* path = row.type() == core::json::Type::Object ? row.find("path") : nullptr;
                    if (path == nullptr || path->type() != core::json::Type::String || path->as_string().empty()) { scan.unknown_because("a package of " + std::string(rows) + " did not read: " + error); continue; }
                    scan.at_root = true, folder_components_into(platform::is_absolute(path->as_string()) ? path->as_string() : platform::join(folder, path->as_string()), scan, 0);
                }
            }
        }
    }
    for (const assets::GamePackage& p : packages) {
        if (!p.modules.empty()) scan.unknown_because("the package " + p.name + " has gameplay modules");
        if (!p.assemblies.empty() && p.project_file.empty()) scan.unknown_because("the package " + p.name + " ships assemblies without their source");
        scan.at_root = true;
        folder_components_into(p.linked.empty() ? p.folder : p.linked, scan, 0);
    }
    read_components(scan);
    census.content_unknown = scan.unknown;
    census.content_known = scan.unknown.empty();
    census.camera_sky = scan.camera_sky;
    census.camera_post = scan.camera_post;
    if (census.content_known) census.camera_msaa = std::max(1u, scan.camera_msaa);  // known content without a camera draws no picture of several samples
    census.dynamic_gi = !census.content_known || scan.dynamic_gi;
    const auto holds = [&](std::uint32_t all) { return (scan.lights & all) == all; };
    census.light_effects = !census.content_known || holds(kLightEffects) || holds(kLightNamed | kShapeSet);
    census.sun_shadow = !census.content_known || holds(kSunShadow) || holds(kDirectional | kShadowsSwitched) || holds(kDirectional | kLightNamed | kShadowsSet);
    census.plain_scene = census.content_known && scan.plain_scene;
    census.penumbra_switch = !census.content_known || scan.penumbra_switch;
}

namespace {
// The project's derivations as the texture store's source while a bind runs; the one before it afterwards.
class DerivedSourceScope {
public:
    DerivedSourceScope(assets::Database& db, TextureStore& store)
        : store_(store), previous_(store.derived_source()), prev_terrain_(store.terrain_array_source()), before_(store.derived_stats()) {
        store.set_derived_source(project_derived_source(db, store));
        store.set_terrain_array_source(project_terrain_array_source(db, store));
    }
    ~DerivedSourceScope() {
        clear_unwritten_derived_blobs(store_);
        store_.set_derived_source(std::move(previous_));
        store_.set_terrain_array_source(std::move(prev_terrain_));
        const TextureStore::DerivedStats& s = store_.derived_stats();
        if (s.bound == before_.bound && s.failed == before_.failed) return;
        core::emit(core::Severity::Info, "renderer", "textures from derivations: " + std::to_string(s.bound - before_.bound) + " bound (" + std::to_string(s.native - before_.native) + " in their format, " + std::to_string(s.decoded - before_.decoded) + " decoded), " +
            std::to_string(s.cache_hits - before_.cache_hits) + " cache hits, " + std::to_string(s.prederived - before_.prederived) + " derived on jobs, " + std::to_string(s.derived - before_.derived) + " at bind, " + std::to_string(s.failed - before_.failed) + " failed, " +
            std::to_string((s.bytes - before_.bytes) >> 20) + " MiB");
    }
    DerivedSourceScope(const DerivedSourceScope&) = delete;
    DerivedSourceScope& operator=(const DerivedSourceScope&) = delete;
private:
    TextureStore& store_;
    TextureStore::DerivedSource previous_;
    TextureStore::TerrainArraySource prev_terrain_;
    TextureStore::DerivedStats before_;
};
std::atomic<std::uint64_t> g_project_asset_binds{0};
}  // namespace

std::uint64_t project_asset_bind_count() noexcept { return g_project_asset_binds.load(std::memory_order_acquire); }

namespace {
// One document's renderer assets; `label` names it in a missing-asset report when it is not a scene of its own.
bool bind_document_renderer_assets(Renderer& renderer, const scene::Project& project, assets::Database& db, const scene::Document& doc, std::string_view label, std::string& error, const RenderSettings* settings, Renderer::AssetOwner owner, assets::AssetRequester requester_override, BindReads reads, DrawBindings* draws, bool beside) {
    db.ensure_indexed();
    // what the rows draw is read off the frame by the renderer's awaiter, with its textures; `beside`: the rest of the document too
    const bool leave_awaited = reads != BindReads::All && renderer.awaiting_assets();
    const std::string doc_label = !label.empty() ? std::string(label) : !doc.name().empty() ? std::string(doc.name()) : std::string(doc.directory());
    auto entity_label = [](const scene::Entity& e) -> std::string { return !e.name.empty() ? e.name : e.id.str(); };
    auto make_req = [&](std::string_view ent, std::string_view comp, std::string_view fld) -> assets::AssetRequester {
        return requester_override.known() ? requester_override : assets::AssetRequester::component_field(doc_label, ent, comp, fld);
    };
    bool ok = true;
    const auto mesh_error = [&](const std::string& key, assets::AssetRequester req, const std::string& reason, bool missing = true) {
        const std::string issue = req.describe() + ": mesh " + key + ": " + reason + "; ";
        if (missing && draws) draws->missing.push_back(issue);
        error += issue;
        ok = false;
    };
    // an asset the renderer's rows ask for: only a reference the index lacks is told here
    const auto leave = [&](const std::string& key, assets::AssetRequester req, const char* what) {
        const assets::AssetId id{std::strtoull(key.c_str(), nullptr, 16)};
        if (id.value == 0) return;
        const assets::AssetId resolved = db.resolve_id(id);
        if (db.find(resolved) != nullptr || db.find_subasset_owner(resolved) != nullptr) { if (draws) draws->loaded = true; return; }
        db.report_missing(id, req);
        const std::string issue = std::string(what) + " asset missing: " + key + " (expected " + db.expected_path(id) + "); ";
        if (draws) draws->missing.push_back(req.describe() + ": " + issue);
        error += issue;
        ok = false;
    };
    // material textures: on a writable project, pre-derive unbound textures on jobs; a read-only pack skips planning here
    const DerivedSourceScope derived_source(db, renderer.textures());
    if (!db.derivations().read_only() && !leave_awaited) {
        const auto material_bound = [&](std::string_view key) {
            const std::uint64_t matid = std::strtoull(std::string(key).c_str(), nullptr, 16);
            const std::string canonical = assets::AssetId{matid}.str();
            return renderer.skybox_bound(matid) || renderer.materials().find(canonical) != 0xFFFFFFFFu || renderer.decal_materials().find(canonical) != 0xFFFFFFFFu;
        };
        const std::vector<DerivedTexturePlan> plans = document_texture_plans(db, doc, kBindTextureProfile, &renderer.textures(), material_bound);
        if (!plans.empty()) {
            const PrederiveResult pre = prederive_textures(db.derivations(), plans, {.store = &renderer.textures()});
            TextureStore::DerivedStats& stats = renderer.textures().derived_stats();
            stats.prederived += pre.derived;
            stats.failed += pre.failed;
            stats.derive_ns += pre.ns;
        }
    }
    const auto manifest = db.manifest_snapshot();
    // references saved against a sub-asset name a re-import changed bind through its alias, said once per document (manual 10)
    if (manifest->has_aliases()) {
        std::vector<assets::AssetId> aliased;
        for (const scene::LocalId id : doc.all()) if (const scene::Entity* e = doc.find(id)) {
            for (const auto& [type, value] : e->components) manifest->collect_aliased(value, aliased);
            if (e->prefab) for (const scene::Override& o : e->prefab->overrides) manifest->collect_aliased(o.value, aliased);
        }
        for (const auto& [type, value] : doc.singletons()) manifest->collect_aliased(value, aliased);
        (void)assets::warn_aliased_references(*manifest, doc.directory().empty() ? doc.name() : doc.directory(), aliased);
    }
    // the intermediates of the models whose materials bind, read once for the whole binding
    std::vector<std::shared_ptr<const assets::Model>> held_models;
    const assets::KeepModels keep;
    // a skybox material and its textures (cubes via cube_mapping, HDR images as RGBA32F)
    auto bind_skybox_value = [&](std::uint64_t sid, std::string_view mat_label, SkyboxMaterial sky) {
        TextureStore::TouchLog touched;
        renderer.textures().set_touch_log(&touched);
        for (auto& [prop, key] : sky.textures) {
            const std::string orig_ref = key;
            key = resolve_manifest_ref(*manifest, key);
            // the texture's sampler state from its import settings: the sky samples each texture with it (six-sided faces clamp)
            if (const assets::ManifestEntry* me = manifest->find_path(key)) {
                assets::SamplerSettings ss;
                std::string serr2;
                if (!assets::parse_sampler_settings(me->settings, ss, serr2)) { error += "skybox texture " + key + ": " + serr2 + "; "; ok = false; }
                else renderer.textures().set_sampler_settings(key, ss);
            }
            if (renderer.textures().find(key) != 0) continue;
            std::vector<std::uint8_t> bytes;
            assets::Image img;
            std::string ierr;
            if (key.empty() || !platform::read_file(platform::join(db.assets_dir(), key), bytes) || !assets::decode_image(bytes, img, ierr)) {
                db.report_missing_reference(orig_ref, assets::AssetRequester::material_slot(mat_label, prop));
                error += "skybox texture missing: " + orig_ref + "; ";
                ok = false;
                continue;
            }
            img.srgb = img.format == assets::PixelFormat::RGBA8;  // colour textures are sRGB unless their settings say otherwise; HDR images are linear
            assets::CubeMapping cube = assets::CubeMapping::None;
            if (const assets::ManifestEntry* me = manifest->find_path(key)) {
                if (const core::json::Value* s = me->settings.find("srgb"); s && s->type() == core::json::Type::Bool) img.srgb = s->as_bool() && img.format == assets::PixelFormat::RGBA8;
                if (const core::json::Value* c = me->settings.find("cube_mapping")) (void)assets::parse_cube_mapping(c->as_string(), cube);
            }
            if (cube != assets::CubeMapping::None) {
                std::array<assets::Image, 6> faces;
                if (!assets::cube_faces(img, cube, faces, ierr) || renderer.textures().add_cube(key, faces) == 0) { error += "cube texture failed: " + key + (ierr.empty() ? std::string() : ": " + ierr) + "; "; ok = false; }
            } else if (renderer.textures().add_image(key, img) == 0) { error += "skybox texture failed: " + key + "; "; ok = false; }
        }
        renderer.textures().set_touch_log(nullptr);
        renderer.bind_skybox(sid, std::move(sky));
        renderer.own_asset(sid, owner);
        renderer.own_asset_textures(sid, touched, owner);
    };
    // a material asset by its id, into the material store, decal store or skyboxes; then bound
    auto bind_material_ref = [&](const std::string& reference, assets::AssetRequester req) {
        const std::uint64_t matid = std::strtoull(reference.c_str(), nullptr, 16);
        const std::string key = assets::AssetId{matid}.str();
        if (core::is_script_local_id(matid)) {
            renderer.warn_foreign_local(matid, req.component.empty() ? std::string("MeshRenderer.material") : std::string(req.component) + "." + std::string(req.field), "material");
            return;
        }
        if (leave_awaited) { leave(key, req, "material"); return; }
        if (renderer.skybox_bound(matid)) { renderer.own_asset(matid, owner); if (draws) draws->loaded = true; return; }
        if (renderer.materials().find(key) == 0xFFFFFFFFu && renderer.decal_materials().find(key) == 0xFFFFFFFFu) {
            // the textures its binding reads go with the material when a release frees it
            TextureStore::TouchLog touched;
            renderer.textures().set_touch_log(&touched);
            const auto rec = db.lookup(assets::AssetId{matid}, nullptr, req);
            MaterialAsset asset;
            std::string text, merr;
            core::json::Value v;
            core::json::ParseError perr;
            const ProjectTextureLoaders loaders = project_texture_loaders(db, renderer);
            const MaterialTextureResolver resolves = project_texture_resolver(db, renderer);
            const MaterialTextureLoader& load = loaders.load;
            const MaterialTextureAssetLoader& load_asset = loaders.load_asset;
            const MaterialTextureImportLoader& load_import = loaders.load_import;
            const std::string mat_label = rec != nullptr && !rec->path.empty() ? rec->path : key;
            const MaterialAssetMissing on_missing = [&db, &mat_label](std::string_view slot, std::string_view reference) {
                db.report_missing_reference(reference, assets::AssetRequester::material_slot(mat_label, slot));
            };
            const bool parsed = rec != nullptr && platform::read_text(platform::join(db.assets_dir(), rec->path), text) && core::json::parse(text, v, perr);
            if (parsed && material_json_kind(v) == MaterialJsonKind::Graph) {
                // a shader graph material (manual chapter 21 "Graph materials")
                std::vector<std::string> issues;
                GraphMaterialLayout layout;
                const auto guids = renderer.graph_guids().get(manifest, db.assets_dir());
                const std::uint32_t gidx = load_graph_material(renderer.materials(), renderer.textures(), key, v, db.assets_dir(), load, issues, load_import, &layout, on_missing, MaterialStore::kAnyWindow, load_asset, guids);
                // kept for runtime copies (new Material(this), renderer.material) and shared edits
                auto source = std::make_shared<GraphMaterialSource>();
                source->assets_dir = db.assets_dir();
                source->guids = guids;
                const core::json::Value* graph_ref = v.find("graph");
                std::string gerr;
                if (graph_ref != nullptr && graph_ref->type() == core::json::Type::String && source->load(db.checked_file(graph_ref->as_string()), gerr))
                    renderer.bind_graph_material_asset(matid, std::move(source), v, key, gidx, std::move(layout));
                for (const std::string& i : issues) { error += "material " + key + " (" + mat_label + "): " + i + "; "; ok = false; }
            } else if (parsed && asset.from_json(v, merr)) {
                if (asset.family() == MaterialFamily::Skybox) {
                    renderer.textures().set_touch_log(nullptr);
                    bind_skybox_value(matid, mat_label, std::move(asset.skybox));
                    return;
                }
                std::vector<std::string> issues;
                // a decal material goes to the decal store (decals.hpp): a projector's, or a decal mesh's
                if (asset.family() == MaterialFamily::Decal) (void)add_decal_material_asset(renderer.decal_materials(), renderer.textures(), key, asset, load, issues, load_import, on_missing);
                else {
                    if (const auto profile = read_project_diffusion(db, *manifest, asset, mat_label)) profile->bind(renderer);
                    (void)add_material_asset(renderer.materials(), renderer.textures(), key, asset, load, issues, load_asset, load_import, on_missing, false, resolves);
                    // kept for instance copies and re-recording, with the samplers its textures were recorded with
                    renderer.bind_material_asset(matid, key, asset);
                    for (const auto& [property, map] : asset.textures) renderer.textures().set_sampler_settings(map, imported_sampler(map, load_import));
                }
                for (const std::string& i : issues) { error += "material " + key + ": " + i + "; "; ok = false; }
            } else if (assets::ModelMaterial mm; rec == nullptr && assets::load_model_material(db, assets::AssetId{matid}, mm, merr, req)) {
                // a model's own material, its "material:<name>" sub-asset: Lit from the model's values and maps
                asset = MaterialAsset::from_model_material(mm.material, mm.model_path);
                if (std::find(held_models.begin(), held_models.end(), mm.model) == held_models.end()) held_models.push_back(mm.model);
                const std::string model_mat_label = mm.model_path + " " + mm.material.name;
                const MaterialAssetMissing on_model_missing = [&db, &model_mat_label](std::string_view slot, std::string_view reference) {
                    db.report_missing_reference(reference, assets::AssetRequester::material_slot(model_mat_label, slot));
                };
                std::vector<std::string> issues;
                (void)add_material_asset(renderer.materials(), renderer.textures(), key, asset, load, issues, load_asset, load_import, on_model_missing, false, resolves);
                renderer.bind_material_asset(matid, key, asset);
                for (const auto& [property, map] : asset.textures) renderer.textures().set_sampler_settings(map, imported_sampler(map, load_import));
                for (const std::string& i : issues) { error += "material " + key + " (" + mm.model_path + " " + mm.material.name + "): " + i + "; "; ok = false; }
                // drawn, but not as the file means it: approximated, not a failed binding
                for (const std::string& i : model_material_issues(mm.material)) core::emit(core::Severity::Warning, "renderer", "material " + mm.model_path + " " + mm.material.name + " approximated: " + i);
            } else {
                db.report_missing(assets::AssetId{matid}, req);
                const std::string issue = "material asset missing: " + key + " (expected " + db.expected_path(assets::AssetId{matid}) + (merr.empty() || merr == "material asset missing" ? std::string(")") : ", " + merr + ")") + "; ";
                if (draws && !parsed) draws->missing.push_back(req.describe() + ": " + issue);
                error += issue;
                ok = false;
            }
            renderer.textures().set_touch_log(nullptr);
            // a terrain's layers lie in arrays under the material's key: their files say which material a changed picture is in
            if (asset.family() == MaterialFamily::Terrain)
                for (const auto& [property, picture] : asset.textures) if (!picture.empty()) touched.read.push_back(picture);
            renderer.own_asset_textures(matid, touched, owner);
        }
        renderer.own_asset(matid, owner, {key});
        const std::uint32_t di = renderer.decal_materials().find(key);
        if (draws && di != 0xFFFFFFFFu) draws->loaded = true;
        if (di != 0xFFFFFFFFu) { renderer.bind_decal_material(matid, di); return; }
        const std::uint32_t mi = renderer.materials().find(key);
        if (draws && mi != 0xFFFFFFFFu) draws->loaded = true;
        renderer.bind_material(matid, mi == 0xFFFFFFFFu ? renderer.materials().default_material() : mi);
    };
    // camera targets first: materials may sample them by the asset's path or id
    if (!beside) for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        const auto cit = e->components.find("Camera");
        if (cit == e->components.end()) continue;
        const core::json::Value* ref = cit->second.find("target_texture");
        if (ref == nullptr || ref->type() != core::json::Type::String || ref->as_string().empty()) continue;
        const std::uint64_t tid = std::strtoull(ref->as_string().c_str(), nullptr, 16);
        if (core::is_script_local_id(tid)) { renderer.warn_foreign_local(tid, "Camera.target_texture", "render texture"); continue; }
        if (renderer.render_texture_size(tid)[0] != 0) continue;
        const std::string ent = entity_label(*e);
        const auto rec = db.lookup(assets::AssetId{tid}, nullptr, make_req(ent, "Camera", "target_texture"));
        std::string text, rerr;
        core::json::Value v;
        core::json::ParseError perr;
        std::uint32_t w = 0, h = 0;
        TextureFormat target_format{};
        if (rec == nullptr || !platform::read_text(platform::join(db.assets_dir(), rec->path), text) || !core::json::parse(text, v, perr) || !parse_render_texture_asset(v, w, h, rerr, &target_format) || !renderer.bind_render_texture(tid, w, h, target_format)) {
            error += "render texture missing: " + ref->as_string() + (rerr.empty() ? std::string() : " (" + rerr + ")") + "; ";
            ok = false;
            continue;
        }
        (void)renderer.alias_render_texture(tid, rec->path);
        (void)renderer.alias_render_texture(tid, ref->as_string());
    }
    // an Environment's sky materials, of a document entity or of the document's singleton
    auto bind_environment = [&](const core::json::Value& environment, std::string_view ent) {
        // Skybox and custom reflection materials with textures: cubes via `cube_mapping`, HDR images as RGBA32F.
        for (const char* field : {"skybox", "custom_reflection"}) {
            const core::json::Value* ref = environment.find(field);
            if (ref == nullptr || ref->type() != core::json::Type::String || ref->as_string().empty()) continue;
            const std::uint64_t sid = std::strtoull(ref->as_string().c_str(), nullptr, 16);
            if (core::is_script_local_id(sid)) { renderer.warn_foreign_local(sid, std::string("Environment.") + field, "material"); continue; }
            if (leave_awaited) { leave(ref->as_string(), make_req(ent, "Environment", field), field); continue; }
            const auto rec = db.lookup(assets::AssetId{sid}, nullptr, make_req(ent, "Environment", field));
            std::string text, serr;
            core::json::Value v;
            core::json::ParseError perr;
            SkyboxMaterial sky;
            if (rec == nullptr || !platform::read_text(platform::join(db.assets_dir(), rec->path), text) || !core::json::parse(text, v, perr) || !sky.from_json(v, serr)) { error += std::string(field) + " material missing: " + ref->as_string() + "; "; ok = false; continue; }
            bind_skybox_value(sid, rec->path, std::move(sky));
        }
    };
    std::vector<std::uint64_t> profiles;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        const std::string ent = entity_label(*e);
        for (const char* kind : {"Volume", "EnvironmentRegion"})
            if (const auto vit = e->components.find(kind); vit != e->components.end())
                if (const core::json::Value* ref = vit->second.find("profile"); ref != nullptr && ref->type() == core::json::Type::String) profiles.push_back(std::strtoull(ref->as_string().c_str(), nullptr, 16));
        for (const char* kind : {"DecalProjector", "GroundPatch"}) if (const auto dit = e->components.find(kind); dit != e->components.end()) {
            const core::json::Value* ref = dit->second.find("material");
            if (ref != nullptr && ref->type() == core::json::Type::String && !ref->as_string().empty()) bind_material_ref(ref->as_string(), make_req(ent, kind, "material"));
        }
        if (!beside) for (const char* kind : {"Volume", "EnvironmentRegion"}) if (const auto vit = e->components.find(kind); vit != e->components.end()) {
            const core::json::Value* pref = vit->second.find("profile");
            if (pref != nullptr && pref->type() == core::json::Type::String && !pref->as_string().empty()) {
                const std::uint64_t pid = std::strtoull(pref->as_string().c_str(), nullptr, 16);
                const assets::AssetId resolved_pid = manifest->resolve(assets::AssetId{pid});
                const auto rec = db.find(resolved_pid);
                const assets::ManifestEntry* entry = rec == nullptr ? manifest->find(resolved_pid) : nullptr;
                const std::string profile_path = rec != nullptr ? rec->path : entry != nullptr ? entry->path : std::string();
                std::string text, perr_text;
                core::json::Value v;
                core::json::ParseError perr;
                VolumeProfile profile;
                if (!profile_path.empty() && platform::read_text(platform::join(db.assets_dir(), profile_path), text) && core::json::parse(text, v, perr) && profile.from_json(v, perr_text)) {
                    renderer.volumes().bind_profile(pid, profile);
                    TextureStore::TouchLog touched;
                    renderer.textures().set_touch_log(&touched);
                    // textures the profile references: lens dirt (sRGB colour) and the user LUT (stored values, no sRGB decode)
                    for (const auto& [key, srgb] : {std::pair<std::string, bool>{profile.settings.bloom.dirt_texture.value, true}, std::pair<std::string, bool>{profile.settings.color_lookup.texture.value, false}, std::pair<std::string, bool>{profile.settings.film_grain.texture.value, false}}) {
                        if (key.empty()) continue;
                        if (renderer.post_texture_binding(key) != nullptr) { touched.read.push_back(key); continue; }
                        const std::string path = resolve_manifest_ref(*manifest, key);
                        std::vector<std::uint8_t> bytes;
                        assets::Image img;
                        std::string ierr;
                        const bool lut = key == profile.settings.color_lookup.texture.value;
                        if (path.empty() || !platform::read_file(platform::join(db.assets_dir(), path), bytes) || !assets::decode_image(bytes, img, ierr)) { error += "volume texture missing: " + key + "; "; ok = false; continue; }
                        // the LUT keeps a 16-bit or float source as half floats; dirt and grain take 8 bits, as the UI's images
                        if (img.format != assets::PixelFormat::RGBA8 && !lut) {
                            assets::Image eight;
                            if (!assets::to_rgba8(std::move(img), eight, ierr)) { error += "volume texture " + key + ": " + ierr + "; "; ok = false; continue; }
                            img = std::move(eight);
                        }
                        img.srgb = srgb;
                        const std::uint32_t index = img.format == assets::PixelFormat::RGBA8 ? renderer.textures().add_rgba8(key, img.width, img.height, img.pixels, srgb) : renderer.textures().add_image(key, img, true);
                        renderer.bind_post_texture(key, index, img.width, img.height);
                    }
                    renderer.textures().set_touch_log(nullptr);
                    renderer.own_asset(pid, owner);
                    renderer.own_asset_textures(pid, touched, owner);
                }
                else {
                    if (profile_path.empty()) db.report_missing(assets::AssetId{pid}, make_req(ent, kind, "profile"));
                    error += "volume profile " + pref->as_string() + (profile_path.empty() ? std::string(" is not in the asset manifest") : " (" + profile_path + ")" + (!perr.message.empty() ? ": " + perr.message : !perr_text.empty() ? ": " + perr_text : std::string(" does not read"))) + "; ";
                    ok = false;
                }
            }
        }
        if (const auto eit = e->components.find("Environment"); eit != e->components.end()) bind_environment(eit->second, ent);
        if (const auto pit = e->components.find("ReflectionProbe"); !beside && pit != e->components.end()) {
            // a Baked probe's faces (`jage probe bake`: OpenEXR or PNG) and a Custom probe's cube texture
            if (const core::json::Value* ref = pit->second.find("baked_texture"); ref != nullptr && ref->type() == core::json::Type::String && !ref->as_string().empty()) {
                const std::uint64_t bid = std::strtoull(ref->as_string().c_str(), nullptr, 16);
                const auto rec = db.lookup(assets::AssetId{bid}, nullptr, make_req(ent, "ReflectionProbe", "baked_texture"));
                std::vector<std::uint8_t> bytes;
                assets::Image img;
                std::string ierr;
                if (rec != nullptr && platform::read_file(platform::join(db.assets_dir(), rec->path), bytes) && assets::decode_image(bytes, img, ierr)) { renderer.bind_reflection_probe_faces(bid, std::move(img)); renderer.own_asset(bid, owner); }
                else { error += "reflection probe texture missing: " + ref->as_string() + "; "; ok = false; }
            }
            if (const core::json::Value* ref = pit->second.find("custom_cubemap"); ref != nullptr && ref->type() == core::json::Type::String && !ref->as_string().empty()) {
                const std::uint64_t cid = std::strtoull(ref->as_string().c_str(), nullptr, 16);
                const auto rec = db.lookup(assets::AssetId{cid}, nullptr, make_req(ent, "ReflectionProbe", "custom_cubemap"));
                std::vector<std::uint8_t> bytes;
                assets::Image img;
                std::string ierr;
                assets::CubeMapping cube = assets::CubeMapping::None;
                if (rec != nullptr) if (const assets::ManifestEntry* me = manifest->find_path(rec->path)) if (const core::json::Value* c = me->settings.find("cube_mapping")) (void)assets::parse_cube_mapping(c->as_string(), cube);
                std::array<assets::Image, 6> faces;
                TextureStore::TouchLog touched;
                renderer.textures().set_touch_log(&touched);
                const bool cubed = rec != nullptr && cube != assets::CubeMapping::None && platform::read_file(platform::join(db.assets_dir(), rec->path), bytes) && assets::decode_image(bytes, img, ierr) && assets::cube_faces(img, cube, faces, ierr) && (renderer.textures().find(rec->path) != 0 || renderer.textures().add_cube(rec->path, faces) != 0);
                renderer.textures().set_touch_log(nullptr);
                if (cubed) {
                    renderer.bind_reflection_cubemap(cid, rec->path);
                    renderer.own_asset(cid, owner);
                    renderer.own_asset_textures(cid, touched, owner);
                } else if (!ierr.empty()) { error += "reflection probe cubemap " + rec->path + ": " + ierr + "; "; ok = false; }
                else { error += "reflection probe cubemap missing or without cube_mapping: " + ref->as_string() + "; "; ok = false; }
            }
        }
        // a spot light's cookie (manual 15, "Light cookies"): the image's mip chain under the cookie's key
        if (const auto lit = e->components.find("Light"); !beside && lit != e->components.end()) {
            if (const core::json::Value* ref = lit->second.find("cookie"); ref != nullptr && ref->type() == core::json::Type::String && !ref->as_string().empty()) {
                const std::uint64_t cid = std::strtoull(ref->as_string().c_str(), nullptr, 16);
                const auto rec = cid != 0 && !core::is_script_local_id(cid) ? db.lookup(assets::AssetId{cid}, nullptr, make_req(ent, "Light", "cookie")) : nullptr;
                std::vector<std::uint8_t> bytes;
                std::vector<assets::Image> mips;
                std::string ierr;
                const bool held = rec != nullptr && renderer.textures().find(light_cookie_key(rec->path)) != 0;
                const bool read = rec != nullptr && (held || (platform::read_file(platform::join(db.assets_dir(), rec->path), bytes) && decode_light_cookie(bytes, mips, ierr)));
                if (cid != 0 && !core::is_script_local_id(cid) && !(read && bind_light_cookie(renderer, cid, rec->path, mips, owner))) {
                    error += "light cookie " + ref->as_string() + (rec == nullptr ? std::string(" is not in the asset database") : " (" + rec->path + ")" + (ierr.empty() ? std::string(" did not load") : ": " + ierr)) + "; ";
                    ok = false;
                }
            }
        }
        // a local light's IES profile (manual 15, "IES profiles"): the file's table under the profile's key
        if (const auto lit = e->components.find("Light"); !beside && lit != e->components.end()) {
            if (const core::json::Value* ref = lit->second.find("profile"); ref != nullptr && ref->type() == core::json::Type::String && !ref->as_string().empty()) {
                const std::uint64_t pid = std::strtoull(ref->as_string().c_str(), nullptr, 16);
                const auto rec = pid != 0 && !core::is_script_local_id(pid) ? db.lookup(assets::AssetId{pid}, nullptr, make_req(ent, "Light", "profile")) : nullptr;
                std::vector<std::uint8_t> bytes;
                std::string ierr;
                const bool held = rec != nullptr && renderer.light_profile_bound(pid);
                if (held) renderer.own_asset(pid, owner);
                else if (rec != nullptr && !platform::read_file(platform::join(db.assets_dir(), rec->path), bytes)) ierr = rec->path + ": the file did not read";
                const bool bound = held || (rec != nullptr && ierr.empty() && load_light_profile(renderer, pid, rec->path, bytes, owner, ierr));
                if (pid != 0 && !core::is_script_local_id(pid) && !bound) {
                    error += "light profile " + ref->as_string() + (rec == nullptr ? std::string(" is not in the asset database") : ": " + ierr) + "; ";
                    ok = false;
                }
            }
        }
        // particle systems and trails (manual chapter 31): their materials, a mesh particle's mesh, a Mesh shape's vertices
        auto ref_of = [](const core::json::Value& c, const char* field) { const core::json::Value* r = c.find(field); return r != nullptr && r->type() == core::json::Type::String ? r->as_string() : std::string(); };
        auto bind_mesh_ref = [&](const std::string& key, assets::AssetRequester req) {
            if (key.empty()) return;
            const std::uint64_t mid = std::strtoull(key.c_str(), nullptr, 16);
            if (core::is_script_local_id(mid)) {
                renderer.warn_foreign_local(mid, req.component.empty() ? std::string("ParticleRenderer.mesh") : std::string(req.component) + "." + std::string(req.field), "mesh");
                return;
            }
            if (leave_awaited) { leave(key, req, "mesh"); return; }
            if (renderer.meshes().find(key) == 0) {
                assets::MeshPrimitive prim;
                core::Sha256 model_hash;
                std::string merr;
                if (!assets::load_model_primitive(db, assets::AssetId{mid}, prim, model_hash, merr, req)) { mesh_error(key, req, merr); return; }
                (void)renderer.meshes().add_primitive(key, prim);
            }
            if (draws) draws->loaded = true;
            renderer.bind_mesh(mid, renderer.meshes().find(key));
            renderer.own_asset(mid, owner, {key});
        };
        if (const auto dit = e->components.find("ParticleCollisionDecal"); dit != e->components.end()) {
            if (const std::string m = ref_of(dit->second, "material"); !m.empty()) bind_material_ref(m, make_req(ent, "ParticleCollisionDecal", "material"));
        }
        if (const auto pit = e->components.find("ParticleRenderer"); pit != e->components.end()) {
            for (const char* field : {"material", "trail_material"}) if (const std::string m = ref_of(pit->second, field); !m.empty()) bind_material_ref(m, make_req(ent, "ParticleRenderer", field));
            const core::json::Value* mode = pit->second.find("render_mode");
            if (mode != nullptr && mode->type() == core::json::Type::String && mode->as_string() == "Mesh") bind_mesh_ref(ref_of(pit->second, "mesh"), make_req(ent, "ParticleRenderer", "mesh"));
        }
        if (const auto tit = e->components.find("TrailRenderer"); tit != e->components.end()) {
            if (const std::string m = ref_of(tit->second, "material"); !m.empty()) bind_material_ref(m, make_req(ent, "TrailRenderer", "material"));
        }
        if (const auto sit = e->components.find("ParticleShape"); (!beside || reads == BindReads::LeaveDrawn) && sit != e->components.end() && !mesh_primitive_sinks().empty()) {
            const core::json::Value* kind = sit->second.find("kind");
            const std::string key = ref_of(sit->second, "mesh");
            if (kind != nullptr && kind->type() == core::json::Type::String && kind->as_string() == "Mesh" && !key.empty()) {
                const std::uint64_t mid = std::strtoull(key.c_str(), nullptr, 16);
                if (core::is_script_local_id(mid)) {
                    renderer.warn_foreign_local(mid, "ParticleShape.mesh", "mesh");
                } else {
                    assets::MeshPrimitive prim;
                    core::Sha256 model_hash;
                    std::string merr;
                    if (assets::load_model_primitive(db, assets::AssetId{mid}, prim, model_hash, merr, make_req(ent, "ParticleShape", "mesh"))) { for (const MeshPrimitiveSink sink : mesh_primitive_sinks()) sink(mid, prim); }
                    else mesh_error(key, make_req(ent, "ParticleShape", "mesh"), merr);
                }
            }
        }
        // a sprite or a sprite mask with its page and every sprite of the page; a sprite's material as a MeshRenderer's (manual 46,
        // "Builds, release and streaming")
        for (const char* type : {"SpriteRenderer", "SpriteMask", "TileRule2D"}) {
            const auto sit = e->components.find(type);
            if (sit == e->components.end()) continue;
            if (const std::string key = ref_of(sit->second, "sprite"); !key.empty()) {
                const std::uint64_t sid = std::strtoull(key.c_str(), nullptr, 16);
                std::string serr;
                if (core::is_script_local_id(sid)) renderer.warn_foreign_local(sid, std::string(type) + ".sprite", "sprite");
                else if (leave_awaited) leave(key, make_req(ent, type, "sprite"), "sprite");
                else if (sid != 0 && !bind_sprite_asset(renderer, db, sid, serr, sprite_bind_profile(db), owner)) {
                    if (sprite_page_of(db, sid) == 0) db.report_missing_reference(key, make_req(ent, type, "sprite"));
                    error += serr + "; ";
                    ok = false;
                }
            }
            if (const std::string m = ref_of(sit->second, "material"); !m.empty()) bind_material_ref(m, make_req(ent, type, "material"));
        }
        // TileLayer2D tileset files (*.tileset.json): bind every sprite asset referenced by the tileset.
        if (const auto tlit = e->components.find("TileLayer2D"); tlit != e->components.end()) {
            if (const std::string ts_key = ref_of(tlit->second, "tile_set"); !ts_key.empty() && ts_key.size() == 16) {
                const std::uint64_t tsid = std::strtoull(ts_key.c_str(), nullptr, 16);
                if (const auto ts_rec = db.find(assets::AssetId{tsid}); ts_rec != nullptr) {
                    std::vector<std::uint8_t> ts_bytes;
                    core::json::Value ts_doc;
                    core::json::ParseError ts_pe;
                    if (platform::read_file(platform::join(db.assets_dir(), ts_rec->path), ts_bytes) &&
                        core::json::parse(std::string_view(reinterpret_cast<const char*>(ts_bytes.data()), ts_bytes.size()), ts_doc, ts_pe) &&
                        ts_doc.type() == core::json::Type::Object) {
                        if (const core::json::Value* tiles_v = ts_doc.find("tiles"); tiles_v != nullptr && tiles_v->type() == core::json::Type::Array) {
                            std::unordered_set<std::uint64_t> bound_ts_sprites;
                            for (const core::json::Value& tv : tiles_v->as_array()) {
                                const std::string sp_key = ref_of(tv, "sprite");
                                if (sp_key.empty()) continue;
                                const std::uint64_t sid = std::strtoull(sp_key.c_str(), nullptr, 16);
                                if (sid == 0 || !bound_ts_sprites.insert(sid).second) continue;
                                std::string serr;
                                if (leave_awaited) leave(sp_key, make_req(ent, "TileLayer2D", "tile_set"), "sprite");
                                else if (!bind_sprite_asset(renderer, db, sid, serr, sprite_bind_profile(db), owner)) {
                                    if (sprite_page_of(db, sid) == 0) db.report_missing_reference(sp_key, make_req(ent, "TileLayer2D", "tile_set"));
                                    error += serr + "; ";
                                    ok = false;
                                }
                            }
                        }
                    }
                }
            }
        }
        // CSG shapes (manual 34): CsgCombine slot materials, CsgBody exterior/interior materials and Mesh source primitive
        if (const auto cit = e->components.find("CsgCombine"); cit != e->components.end()) {
            if (const core::json::Value* mats = cit->second.find("materials"); mats != nullptr && mats->type() == core::json::Type::Array) {
                for (const core::json::Value& m : mats->as_array())
                    if (m.type() == core::json::Type::String && !m.as_string().empty())
                        bind_material_ref(m.as_string(), make_req(ent, "CsgCombine", "materials"));
            }
        }
        if (const auto bit = e->components.find("CsgBody"); bit != e->components.end()) {
            for (const char* field : {"material", "interior_material"})
                if (const std::string m = ref_of(bit->second, field); !m.empty()) bind_material_ref(m, make_req(ent, "CsgBody", field));
            if ((!beside || reads == BindReads::LeaveDrawn) && !mesh_primitive_sinks().empty()) {
                if (const core::json::Value* src = bit->second.find("source"); src != nullptr && src->type() == core::json::Type::Object) {
                    const core::json::Value* kind = src->find("kind");
                    const std::string key = ref_of(*src, "mesh");
                    if (kind != nullptr && kind->type() == core::json::Type::String && kind->as_string() == "Mesh" && !key.empty()) {
                        const std::uint64_t mid = std::strtoull(key.c_str(), nullptr, 16);
                        if (core::is_script_local_id(mid)) {
                            renderer.warn_foreign_local(mid, "CsgBody.source.mesh", "mesh");
                        } else {
                            assets::MeshPrimitive prim;
                            core::Sha256 model_hash;
                            std::string merr;
                            if (assets::load_model_primitive(db, assets::AssetId{mid}, prim, model_hash, merr, make_req(ent, "CsgBody", "source.mesh"))) {
                                for (const MeshPrimitiveSink sink : mesh_primitive_sinks()) sink(mid, prim);
                            } else {
                                error += "csg body mesh " + key + ": " + merr + "; ";
                                ok = false;
                            }
                        }
                    }
                }
            }
        }
        const auto it = e->components.find("MeshRenderer");
        if (it == e->components.end()) continue;
        const core::json::Value* mesh_ref = it->second.find("mesh");
        const core::json::Value* mat_ref = it->second.find("material");
        if (!beside && e->components.contains("Cloth")) {
            PreparedCloth cloth;
            std::string why;
            if (load_cloth(db, *e, cloth, why)) renderer.bind_cloth(std::move(cloth));
            else { error += ent + ": " + why + "; "; ok = false; }
        }
        if (leave_awaited) continue;
        if (mesh_ref != nullptr && mesh_ref->type() == core::json::Type::String && !mesh_ref->as_string().empty()) {
            const std::string& key = mesh_ref->as_string();
            const std::uint64_t mid = std::strtoull(key.c_str(), nullptr, 16);
            if (core::is_script_local_id(mid)) {
                renderer.warn_foreign_local(mid, "MeshRenderer.mesh", "mesh");
            } else {
                // a model or its "mesh:<name>" sub-asset (assets::load_model_primitive's rule): every primitive its own entry with its LOD derivation
                const bool skinned = e->components.contains("SkinnedMesh") && !renderer.has_skin(mid);
                const assets::AssetRequester mesh_req = make_req(ent, "MeshRenderer", "mesh");
                bool mesh_ok = true;
                if (!renderer.mesh_parts_bound(mid) || skinned) {
                    std::vector<assets::MeshPrimitive> prims;
                    core::Sha256 model_hash;
                    std::string merr;
                    if (!assets::load_model_primitives(db, assets::AssetId{mid}, prims, model_hash, merr, mesh_req)) { mesh_error(key, mesh_req, merr); mesh_ok = false; }
                    if (mesh_ok) {
                        assets::MeshSkin skin;
                        const bool skin_ok = !skinned || assets::load_model_skin(db, assets::AssetId{mid}, skin, merr, mesh_req);
                        std::vector<std::uint32_t> parts;
                        const bool later = renderer.levels_beside() && !assets::meshes_derived(db.derivations(), model_hash, prims, assets::MeshTarget{});
                        for (std::size_t p = 0; p < prims.size(); ++p) {
                            const std::string part_key = p == 0 ? key : key + "#" + std::to_string(p);
                            assets::MeshBlob blob;
                            std::string derr;
                            if (later || !assets::derive_mesh(db.derivations(), prims[p], model_hash, assets::MeshTarget{}, blob, derr)) blob = assets::full_level(prims[p]);
                            if (renderer.meshes().find(part_key) == 0) (void)renderer.meshes().add(part_key, blob);
                            parts.push_back(renderer.meshes().find(part_key));
                            if ((skinned || !prims[p].shapes.empty()) && (!skin_ok || !renderer.bind_skin(mesh_part_key(mid, static_cast<std::uint32_t>(p)), blob, skin.inverse_bind))) mesh_error(key, mesh_req, "skin: " + merr, false);
                        }
                        renderer.bind_mesh_parts(mid, parts);
                        if (later) renderer.want_levels({mid, model_hash, std::move(parts)});
                    }
                }
                if (mesh_ok) {
                    if (draws) draws->loaded = true;
                    renderer.bind_mesh(mid, renderer.meshes().find(key));
                    std::vector<std::string> part_keys;
                    for (std::uint32_t p = 0; p < renderer.mesh_part_count(mid); ++p) part_keys.push_back(p == 0 ? key : key + "#" + std::to_string(p));
                    renderer.own_asset(mid, owner, std::move(part_keys));
                }
            }
        }
        if (mat_ref != nullptr && mat_ref->type() == core::json::Type::String && !mat_ref->as_string().empty()) bind_material_ref(mat_ref->as_string(), make_req(ent, "MeshRenderer", "material"));
        if (const core::json::Value* list = it->second.find("materials"); list != nullptr && list->type() == core::json::Type::Array)
            for (const core::json::Value& m : list->as_array()) if (m.type() == core::json::Type::String && !m.as_string().empty()) bind_material_ref(m.as_string(), make_req(ent, "MeshRenderer", "materials"));
    }
    if (const auto sit = doc.singletons().find("Environment"); sit != doc.singletons().end()) bind_environment(sit->second, "singleton");
    if (label.empty()) renderer.note_document_profiles(doc.name(), std::move(profiles));
    // impostors (manual chapter 15, "Impostors"): each Impostor component's derivation, uploaded once per bake and bound by its key
    if (ImpostorsBeside* maker = renderer.impostors_beside(); maker != nullptr || !beside) {
        std::vector<ProjectImpostor> impostors;
        std::string impostor_error;
        const std::string built_prof = built_texture_profile(db);
        const std::string imp_profile = !built_prof.empty() ? built_prof : shaders::default_profile();
        std::vector<ImpostorRequest> requests;
        bool impostors_ok = impostor_requests(doc, settings != nullptr ? *settings : RenderSettings{}, requests, impostor_error);
        if (maker != nullptr) maker->want(std::move(requests), owner, label.empty() ? doc.name() : label);
        else impostors_ok = derive_impostors(db, requests, imp_profile, impostors, impostor_error, ImpostorDerivation{.capture = may_capture(renderer)}) && impostors_ok;
        if (!impostors_ok) { error += impostor_error; ok = false; }
        for (const ProjectImpostor& pi : impostors) {
            const std::uint32_t material = renderer.add_impostor("impostor/" + pi.texture_derivation.hex(), pi.blob, pi.textures, &pi.source);
            if (material == 0xFFFFFFFFu) { error += pi.name + ": the impostor did not upload; "; ok = false; continue; }
            renderer.bind_impostor(pi.key, material);
            renderer.own_impostor(std::strtoull(pi.mesh.c_str(), nullptr, 16), pi.key, "impostor/" + pi.texture_derivation.hex(), owner);
        }
    }
    if (beside) return ok;
    // far-field proxies (manual chapter 15, "Far-field proxies"): the scene's baked cells, as `jage hlod bake` left them
    if (!doc.name().empty()) {
        std::vector<assets::HlodProxy> proxies;
        std::string hlod_error;
        std::string folder;
        if (!hlod_folder(project, doc.name(), folder, hlod_error) || !load_scene_hlod(folder, proxies, hlod_error, project.resolved_root().get()) || !renderer.add_hlod_proxies("scene:" + std::string(doc.name()), proxies, hlod_error)) { error += hlod_error + "; "; ok = false; }
        else if (!proxies.empty()) renderer.own_hlod_set(doc.name(), "scene:" + std::string(doc.name()), owner);
    }
    return ok;
}

// The rest of a document goes to the renderer's awaiter: nothing of it is read here.
bool await_extra_document(Renderer& renderer, const scene::Project& project, const scene::Document& doc, const RenderSettings* settings, bool effects, std::string& error) {
    AwaitedDocument asked;
    asked.effects = effects;
    const std::shared_ptr<scene::Document> extra = extra_document(doc, effects, effects);
    if (!doc.name().empty()) {
        const std::string set = "scene:" + std::string(doc.name());
        std::string folder, index, why;
        if (!hlod_folder(project, doc.name(), folder, why) || !platform::checked_child(project.resolved_root().get(), folder, "index.json", index, why)) {
            error += why + "; ";
            return false;
        }
        asked.far_field = platform::exists(index);
        if (!asked.far_field) renderer.remove_hlod_proxies(set);
    }
    if (extra->all().empty() && !asked.far_field) {
        if (effects) renderer.note_document_assets(doc.name(), {});
        return true;
    }
    for (const scene::LocalId id : extra->all()) {
        const scene::Entity* e = extra->find(id);
        struct Local { const char* component; const char* field; const char* label; const char* kind; };
        for (const Local& l : {Local{"Camera", "target_texture", "Camera.target_texture", "render texture"}, Local{"ParticleShape", "mesh", "ParticleShape.mesh", "mesh"}}) {
            const auto it = e->components.find(l.component);
            const core::json::Value* ref = it != e->components.end() ? it->second.find(l.field) : nullptr;
            if (ref != nullptr && ref->type() == core::json::Type::String) renderer.warn_foreign_local(std::strtoull(ref->as_string().c_str(), nullptr, 16), l.label, l.kind);
        }
    }
    asked.scene = std::string(doc.name());
    asked.asker = renderer.document_asker();
    if (effects) for (const DocumentSinkBeside& sink : document_sinks_beside())
        if (std::shared_ptr<const void> word = sink.expect != nullptr ? sink.expect(*extra, asked.asker) : nullptr; word != nullptr) asked.expected.push_back(std::move(word));
    asked.document = extra;
    asked.settings = std::make_shared<const RenderSettings>(settings != nullptr ? *settings : RenderSettings{});
    renderer.await_document(std::move(asked));
    return true;
}
}  // namespace

bool bind_project_assets(Renderer& renderer, const scene::Project& project, assets::Database& db, const scene::Document& doc, std::string& error, const RenderSettings* settings, Renderer::AssetOwner owner, assets::AssetRequester requester_override, BindReads reads, DrawBindings* draws) {
    JAGE_PROFILE_ZONE("bind-project-assets", "renderer");
    g_project_asset_binds.fetch_add(1, std::memory_order_relaxed);
    const bool beside = reads != BindReads::All && renderer.awaiting_documents(), effects = beside && reads == BindReads::LeaveAwaited;
    bool ok = bind_document_renderer_assets(renderer, project, db, doc, {}, error, settings, owner, requester_override, reads, draws, beside);
    if (beside) ok = await_extra_document(renderer, project, doc, settings, effects, error) && ok;
    std::vector<std::uint64_t> named;
    for (const auto& [sink, off_frame] : sink_list()) {
        if (effects && off_frame.read != nullptr) continue;
        std::vector<SinkDocument> bind_too;
        if (!sink(db, doc, bind_too, error)) ok = false;
        for (const SinkDocument& d : bind_too) {
            const std::vector<std::uint64_t> ids = scene::document_asset_ids(d.document);
            named.insert(named.end(), ids.begin(), ids.end());
            if (!d.document.all().empty()) ok = bind_document_renderer_assets(renderer, project, db, d.document, d.label, error, settings, owner, requester_override, reads, draws, false) && ok;
            if (d.textures.empty() && d.linear_textures.empty()) continue;
            TextureStore::TouchLog touched;
            renderer.textures().set_touch_log(&touched);
            auto bind_ids = [&](const std::vector<std::uint64_t>& ids, bool default_linear) {
                for (const std::uint64_t id : ids) {
                    std::string why;
                    const std::string key = bind_texture_asset(renderer, db, id, why, {}, d.owner_asset == 0, default_linear);
                    if (key.empty()) { error += d.label + ": " + why + "; "; ok = false; continue; }
                    renderer.bind_asset_texture(id, key);
                }
            };
            bind_ids(d.textures, false);
            bind_ids(d.linear_textures, true);
            renderer.textures().set_touch_log(nullptr);
            if (d.owner_asset != 0) { renderer.own_asset(d.owner_asset, owner); renderer.own_asset_textures(d.owner_asset, touched, owner); }
        }
    }
    if (!effects) renderer.note_document_assets(doc.name(), std::move(named));
    return ok;
}

std::string bind_texture_asset(Renderer& renderer, const std::string& project_folder, std::uint64_t id, std::string& error, assets::AssetRequester requester) {
    assets::Database db(project_folder);
    if (!db.open()) { error = "asset database did not open"; return {}; }
    return bind_texture_asset(renderer, db, id, error, requester);
}

std::string bind_texture_asset(Renderer& renderer, assets::Database& db, std::uint64_t id, std::string& error, assets::AssetRequester requester, bool pin, bool default_linear, bool* by_path_refused) {
    if (by_path_refused != nullptr) *by_path_refused = false;
    if (core::is_script_local_id(id)) {
        const std::string label = !requester.component.empty() ? std::string(requester.component) + "." + std::string(requester.field) : !requester.field.empty() ? std::string(requester.field) : std::string("texture");
        renderer.warn_foreign_local(id, label, "texture");
        return {};
    }
    const auto rec = db.lookup(assets::AssetId{id}, nullptr, requester);
    if (rec == nullptr) { error = "texture asset missing: " + assets::AssetId{id}.str() + " (expected " + db.expected_path(assets::AssetId{id}) + ")"; return {}; }
    const std::string reference = rec->path;
    if (pin) renderer.pin_texture(reference);
    const ProjectTextureLoaders loaders = project_texture_loaders(db, renderer);
    // a texture no material samples is colour data unless its import or caller asks for linear
    MaterialTextureImport imp;
    const bool has_imp = loaders.load_import(reference, imp);
    const bool is_color = has_imp && imp.srgb >= 0 ? imp.srgb == 1 : !(default_linear || (has_imp && imp.normal_map));
    const bool is_normal = has_imp && imp.normal_map;
    const bool is_height = has_imp && imp.role == assets::TextureRole::Height;
    const assets::TextureRole role = is_normal ? assets::TextureRole::Normal : is_height ? assets::TextureRole::Height : has_imp ? imp.role : default_linear ? assets::TextureRole::Mask : assets::TextureRole::Color;
    // a texture file of a 3D or cube texture binds as it is stored (the VFX graph's 3D, signed distance, vector field and cube samplers)
    assets::TextureFile head;
    std::string head_error;
    const auto manifest_for_tex = db.manifest_snapshot();
    const std::string resolved_tex = resolve_manifest_ref(*manifest_for_tex, reference);
    if (resolved_tex.ends_with(".texture") && loaders.load_asset && assets::read_texture_file_header(db.checked_file(resolved_tex), head, head_error) && (head.packed() || head.kind != assets::TextureFile::Kind::Texture2D)) {
        if (renderer.textures().find(reference) != 0) return reference;
        assets::TextureFile tf;
        if (loaders.load_asset(reference, tf) && (tf.packed() || tf.kind != assets::TextureFile::Kind::Texture2D)) {
            std::uint32_t index = 0;
            if (tf.packed()) index = renderer.textures().add_packed(reference, tf);
            else if (tf.kind == assets::TextureFile::Kind::Texture3D) index = renderer.textures().add_volume(reference, tf.width, tf.height, tf.depth, tf.rgba8, tf.srgb);
            else {
                std::array<assets::Image, 6> faces;
                for (std::uint32_t f = 0; f < 6; ++f) faces[f] = assets::texture_file_face(tf, f);
                index = renderer.textures().add_cube(reference, faces);
            }
            if (index == 0) { error = "texture " + reference + " did not upload"; return {}; }
            renderer.textures().set_sampler_settings(reference, tf.sampler);
            return reference;
        }
    }
    std::string store_key;
    // reader is unknown at upload: keep all 4 channels (RGBA16Unorm for 16-bit data) so any runtime slot or graph input reads every channel
    if (find_material_texture(renderer.textures(), reference, 4, store_key) != 0) {
        if (pin) renderer.pin_texture(store_key);
        if (!renderer.textures().has_sampler_settings(store_key)) renderer.textures().set_sampler_settings(store_key, imported_sampler(reference, loaders.load_import));
        return store_key;
    }
    if (pin) renderer.pin_texture(store_key);
    bool bound = false, pack_error = false;
    std::string derr;
    {
        const DerivedSourceScope derived_source(db, renderer.textures());
        const TextureBinding bind = texture_binding(role, true);
        bound = add_derived_texture(renderer.textures(), reference, is_color, bind.role == assets::TextureRole::Normal, bind.rgb_normal, false, pack_error, derr, bind.role == assets::TextureRole::Height, store_key, by_path_refused) != 0;
    }
    if (pack_error) { error = derr; return {}; }
    if (!bound) {
        assets::Image img;
        if (!loaders.load(reference, img)) { error = "texture " + reference + " did not load"; return {}; }
        std::string why;
        if (!prepare_material_image(img, is_color, role, imp.compression, "texture", reference, why, true, false)) { error = std::move(why); return {}; }
        if (add_material_image(renderer.textures(), reference, img, loaders.load_import, is_normal, store_key) == 0) { error = "texture " + reference + " did not upload"; return {}; }
    }
    renderer.textures().set_sampler_settings(store_key, imported_sampler(reference, loaders.load_import));
    return store_key;
}

}  // namespace jage::renderer
