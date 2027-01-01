// The render service: runtime meshes, textures, render textures and materials, camera math and rendering (chapter 15). Without a
// bound renderer the objects live in a CPU store under their ids; binding a renderer moves them in.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/vox.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/post.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/sorting_layers.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/renderer/sprite_assets.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#if JAGE_SCRIPT_VEGETATION
#include "jage/vegetation/drawn.hpp"
#endif
#include "jage/vfx/stop.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/sample_assets.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::scripting::bindings::detail {
namespace {

using renderer::DynamicMesh;
using renderer::RuntimeMaterial;
using renderer::RuntimeTexture;

struct LocalTexture {
    RuntimeTexture texture;
    bool mip_chain = true;
    bool render = false;  // a render texture: size only until a renderer holds it or a headless blit fills it
    bool render_has_pixels = false;
    renderer::TextureFormat render_format = renderer::TextureFormat::RGBAFloat;
    std::uint32_t width = 0, height = 0;
    assets::SamplerSettings render_sampler = [] { assets::SamplerSettings s; s.wrap_u = s.wrap_v = s.wrap_w = assets::TextureWrap::Clamp; return s; }();
};

struct EntityPropertyKey {
    ecs::World* world = nullptr;
    std::uint64_t entity = 0;
    bool operator==(const EntityPropertyKey&) const noexcept = default;
};

struct EntityPropertyKeyHash {
    std::size_t operator()(const EntityPropertyKey& k) const noexcept {
        std::size_t h = std::hash<ecs::World*>{}(k.world);
        h ^= std::hash<std::uint64_t>{}(k.entity) + static_cast<std::size_t>(0x9e3779b97f4a7c15ULL) + (h << 6) + (h >> 2);
        return h;
    }
};

struct EntityPropertyRecord {
    std::uint64_t block_id = 0;
    std::map<std::string, float> floats;
    std::map<std::string, schema::Color> colors;
    std::map<std::string, schema::Vec4> vectors;
    std::map<std::string, std::uint64_t> textures;
};

struct GlobalTexture {
    std::uint64_t id = 0;
    bool resolved = false;
    bool pending = false;
};

struct Store {
    std::map<std::uint64_t, std::pair<std::string, DynamicMesh>> meshes;
    std::map<std::uint64_t, LocalTexture> textures;
    std::set<std::string, std::less<>> shader_warnings;
    std::map<std::uint64_t, RuntimeMaterial> materials;
    std::map<std::uint64_t, renderer::PropertyBlock> property_blocks;
    std::unordered_map<EntityPropertyKey, EntityPropertyRecord, EntityPropertyKeyHash> entity_property_blocks;
    std::uint64_t upload_binding = 1;  // moves with every renderer bound: an upload staged on one before is done
    std::unordered_map<std::uint64_t, std::array<std::uint32_t, 2>> render_textures;  // ids and declared sizes of render textures in the bound renderer
    struct DeclaredRenderTexture { bool valid = false; std::uint32_t width = 0, height = 0; };
    std::unordered_map<std::uint64_t, DeclaredRenderTexture> declared_render_textures;  // parsed *.rendertexture.json assets by id
    AssetStamp declared_rt_stamp{};
    std::set<std::uint64_t> renderer_meshes, renderer_textures, renderer_materials, renderer_property_blocks;
    std::set<std::uint64_t> instanced;  // materials made by material_instance: asking again returns them
    renderer::ShaderGlobals project_globals;  // shader-globals.json: what a global holds until a system sets it
    std::set<std::string, std::less<>> globals_to_end;  // names the ended run set, still in its renderer
    bool looking_again = false;              // a texture still not there is no news
    std::size_t project_globals_open = 0;     // how many of their textures are not there yet
    std::uint64_t globals_revision = 1;       // moves with every value a system or the project set
    std::map<std::string, schema::Vec4, std::less<>> globals;
    std::map<std::string, std::vector<float>, std::less<>> global_arrays;
    // asset meshes read on the CPU, and the project's asset database they load from
    std::map<std::uint64_t, std::unique_ptr<DynamicMesh>> asset_meshes;
    struct MeshRead {
        std::atomic<bool> done{false};
        std::unique_ptr<DynamicMesh> mesh;
        std::uint64_t revision = 0;
    };
    std::map<std::uint64_t, std::shared_ptr<MeshRead>> mesh_reads;
    std::map<std::uint64_t, std::uint64_t> failed_imports;
    struct MaterialRead {
        std::atomic<bool> done{false};
        std::optional<assets::ModelMaterial> result;
        std::uint64_t revision = 0;
    };
    std::map<std::uint64_t, std::shared_ptr<MaterialRead>> material_reads;
    struct Rebind {
        assets::detail::ImportWait imports;
        renderer::Renderer::MissedAsset kind;
        bool script;
    };
    std::map<std::uint64_t, Rebind> rebinds;
    assets::KeptModels kept_models;  // of this frame
    std::unique_ptr<assets::Database> db;
    std::string db_folder;
    std::map<std::string, GlobalTexture, std::less<>> global_textures;
    bool globals_pending = false;
    std::map<std::uint64_t, std::string> asset_textures;  // texture assets loaded for globals and runtime materials, by id
    std::map<std::uint64_t, renderer::VolumeProfile> volume_profiles;  // made in code, bound again when a renderer binds
    std::map<std::string, renderer::DiffusionProfile, std::less<>> diffusion_profiles;  // made in code, bound again when a renderer binds
    struct ReadMaterial { RuntimeMaterial value, original; };
    std::map<std::uint64_t, ReadMaterial> asset_materials;              // material assets read without a renderer, and as their files hold them
    std::map<std::uint64_t, std::uint64_t> copy_sources;                // the asset a copy's textures come with, by the copy's id
    std::optional<renderer::GraphGuidCache> asset_material_guids{std::in_place};                      // the project's guid: map their graphs share
    std::set<std::uint64_t> missing_materials, missing_textures, refused_textures;        // asset ids whose lookup missed, cleared on database scan/import or reset
    const assets::Database* missing_db = nullptr;
    std::uint64_t missing_db_revision = 0;
    std::uint64_t material_bind_attempts = 0;
    RenderBindingStats stats;
    std::set<std::uint64_t> draw_materials;                             // materials a draw named and the renderer was asked to bind
    std::set<std::uint64_t> asked_materials;                            // materials code took that come off the frame, pinned while it holds them
    std::set<std::uint64_t> foreign_local_warned;                       // foreign script-local ids already warned
    std::unordered_map<std::uint64_t, std::string> object_names;        // current diagnostic names of script-created render objects
    std::map<std::uint64_t, JageSpriteInfo> runtime_sprites;              // Sprite.Create's, by sprite id
    struct SpritePreload { std::vector<std::uint64_t> ids; bool pinned = false; };  // pinned: a renderer took its pins
    std::map<std::uint64_t, SpritePreload> sprite_preloads;               // Sprites.Preload handles
    std::uint64_t next_sprite_preload = 0;
    std::uint64_t counter = 0;
    struct LocalTextureReadback {
        std::uint32_t width = 0, height = 0;
        std::vector<std::uint8_t> rgba8;
    };
    std::map<std::uint64_t, LocalTextureReadback> local_readbacks;
    std::uint64_t next_local_readback_id = 0;
    std::uint64_t png_id = 0, png_version = 0;
    std::vector<std::uint8_t> png;
    bool warned = false;
};

// Edit Mode's own objects: the Scene view's renderer holds them, the services' store and host stand aside while a system runs.
struct EditStage {
    Store store;
    renderer::Renderer* renderer = nullptr;
    bool on = false;
    std::uint32_t owner = 0;                                    // whose call runs, 0 none
    std::map<std::uint32_t, std::vector<std::uint64_t>> made;   // the ids of an owner's objects
    renderer::Renderer* host_renderer = nullptr;                // the services' while the stage is on
    rhi::Device* host_device = nullptr;
    void (*host_gate)(void* user) = nullptr;
    std::uint64_t releases = 1;
};
EditStage& edit_stage() {
    static auto* s = new EditStage();
    return *s;
}
Store& store() {
    static auto* s = new Store();
    EditStage& e = edit_stage();
    return e.on ? e.store : *s;
}
void made_by_owner(std::uint64_t id) {
    if (EditStage& e = edit_stage(); e.on && e.owner != 0 && id != 0) e.made[e.owner].push_back(id);
}

// The renderer for a call that touches the device or what the recording reads: through the gate, the staged draws drawn first.
renderer::Renderer* bound() {
    if (host().gate != nullptr) ++store().stats.gate_calls;
    gate();
    renderer::Renderer* r = host().renderer;
    if (r != nullptr) render_apply_staged(*r);
    return r;
}
// The renderer for a call that only stages data the next frame's declaration reads (draws, values, CPU copies): no gate.
renderer::Renderer* staged() { return host().renderer; }

// the asset database the services read: the bound live one (the editor's or host's), else the project's on disk, opened and indexed once per folder
assets::Database* database(std::string_view folder) {
    if (host().assets != nullptr) { host().assets->ensure_indexed(); return host().assets; }
    if (folder.empty()) return nullptr;
    Store& s = store();
    if (!s.db || s.db_folder != folder) {
        s.db = std::make_unique<assets::Database>(folder);
        s.db_folder = std::string(folder);
        s.mesh_reads.clear();
        s.failed_imports.clear();
        s.material_reads.clear();
        s.rebinds.clear();
        s.asset_meshes.clear();
        s.missing_materials.clear();
        s.missing_textures.clear();
        s.refused_textures.clear();
        if (!s.db->open()) { s.db.reset(); return nullptr; }
        s.db->ensure_indexed();
    }
    return s.db.get();
}

// strict vfx spawn binds a particle asset no renderer bound from the database the services read (manual 31, "Particle assets")
bool vfx_bind_asset(std::uint64_t id, std::string& error) {
    const std::lock_guard lock(services_mutex());
    assets::Database* db = database(project_folder());
    if (db == nullptr) { error = "no asset database in " + project_folder(); return false; }
    return vfx::bind_database_asset(*db, id, error);
}
[[maybe_unused]] const bool g_vfx_resolver = (vfx::set_asset_resolver(&vfx_bind_asset), true);
// and a VFX graph's stop count binds the graph no renderer bound the same way (manual 49, "Bound graphs")
bool vfx_bind_graph(std::uint64_t id, std::string& error) {
    const std::lock_guard lock(services_mutex());
    assets::Database* db = database(project_folder());
    if (db == nullptr) { error = "no asset database in " + project_folder(); return false; }
    return vfx::bind_database_graph(*db, id, error);
}
[[maybe_unused]] const bool g_vfx_graph_resolver = (vfx::set_graph_resolver(&vfx_bind_graph), true);
// a texture a script set on a graph effect that no scene named: bound from the same database, a scene asset released once unnamed
bool vfx_bind_graph_texture(renderer::Renderer& r, std::uint64_t id, std::string& error) {
    const std::lock_guard lock(services_mutex());
    assets::Database* db = database(project_folder());
    if (db == nullptr) { error = "no asset database in " + project_folder(); return false; }
    renderer::TextureStore::TouchLog touched;
    r.textures().set_touch_log(&touched);
    const std::string key = renderer::bind_texture_asset(r, *db, id, error, {}, false);
    r.textures().set_touch_log(nullptr);
    if (key.empty()) return false;
    r.bind_asset_texture(id, key);
    r.own_asset(id, renderer::Renderer::AssetOwner::Scenes);
    r.own_asset_textures(id, touched, renderer::Renderer::AssetOwner::Scenes);
    return true;
}
[[maybe_unused]] const bool g_vfx_texture_binder = (vfx::set_graph_texture_binder(&vfx_bind_graph_texture), true);
// a mesh or point cache a script set on a graph effect that no scene named: bound from the same database
bool vfx_bind_graph_sample(std::uint64_t id, std::string& error) {
    const std::lock_guard lock(services_mutex());
    assets::Database* db = database(project_folder());
    if (db == nullptr) { error = "no asset database in " + project_folder(); return false; }
    return vfx::bind_sample_asset(*db, id, error);
}
[[maybe_unused]] const bool g_vfx_sample_binder = (vfx::set_graph_sample_binder(&vfx_bind_graph_sample), true);

}  // namespace

bool vfx_bind_document(const scene::Document& expanded, std::string& error) {
    const std::lock_guard lock(services_mutex());
    assets::Database* db = database(project_folder());
    if (db == nullptr) return true;
    std::vector<renderer::SinkDocument> emitters;
    return vfx::bind_document_assets(*db, expanded, emitters, error);
}

namespace {
void copy_rebased_transforms(scene::Document& doc, const core::json::Value& node) {
    const auto* transform = node.find("components")->find("Transform");
    if (transform != nullptr) {
        const auto id = scene::LocalId::parse(node.find("id")->as_string());
        if (auto* entity = doc.find(id)) entity->components["Transform"] = *transform;
    }
    for (const auto& child : node.find("children")->as_array()) copy_rebased_transforms(doc, child);
}

void apply_basis(scene::Document& doc, const assets::AssetRecord& record) {
    const auto* basis = record.metadata.find("rebased");
    if (basis == nullptr) return;
    std::vector<std::string> ids;
    for (const auto& sub : record.subassets) ids.push_back(sub.id.str());
    for (const auto root : doc.roots()) {
        auto tree = doc.entity_json(root);
        if (assets::rebase_placed_model(tree, *basis, ids).nodes > 0) copy_rebased_transforms(doc, tree);
    }
}

bool fbx_path(std::string_view path) {
    const auto ext = platform::extension(path);
    return ext.size() == 4 && (ext[1] == 'f' || ext[1] == 'F') && (ext[2] == 'b' || ext[2] == 'B') && (ext[3] == 'x' || ext[3] == 'X');
}
}  // namespace

void request_document_models(const scene::Project& project, const scene::Document& doc) {
    auto* db = database(project.folder());
    if (!db) return;
    std::set<std::uint64_t> seen;
    for (const auto raw : scene::document_asset_ids(doc)) {
        if (core::is_script_local_id(raw)) continue;
        const auto id = db->resolve_id(assets::AssetId{raw});
        auto record = db->find(id);
        if (!record) record = db->find_subasset_owner(id);
        if (!record || record->kind != assets::Kind::Model || !seen.insert(record->id.value).second) continue;
        assets::AssetRecord ready;
        (void)db->ensure_imported(record->id, ready);
    }
}

void finish_prefab_models(scene::Document& doc, std::span<const std::uint64_t> models) {
    auto* db = database(project_folder());
    if (!db) return;
    for (const auto id : models) {
        const auto record = db->find(assets::AssetId{id});
        if (record && record->imported) apply_basis(doc, *record);
    }
}

void prepare_prefab_models(const scene::Project& project, scene::Document& doc, std::vector<std::uint64_t>& waiting) {
    if (host().built_project) return;
    std::set<std::uint64_t> seen;
    assets::Database* db = nullptr;
    for (const auto id : doc.all()) {
        const auto* entity = doc.find(id);
        const auto renderer = entity->components.find("MeshRenderer");
        if (renderer == entity->components.end()) continue;
        const auto* mesh = renderer->second.find("mesh");
        if (mesh == nullptr || mesh->type() != core::json::Type::String) continue;
        const auto ref = assets::AssetId::parse(mesh->as_string());
        if (!ref.valid() || core::is_script_local_id(ref.value)) continue;
        if (db == nullptr) db = database(project.folder());
        if (db == nullptr) return;
        const auto model = db->find_subasset_owner(ref);
        if (!model || model->kind != assets::Kind::Model || model->importer_version >= assets::kModelRebaseVersion) continue;
        if (!fbx_path(model->path) || !seen.insert(model->id.value).second) continue;

        // A first import can rewrite the file after the template has read it.
        assets::AssetRecord imported;
        if (!model->imported && !db->ensure_imported(model->id, imported)) {
            if (imported.in_flight) waiting.push_back(model->id.value);
            continue;
        }
        const auto& record = model->imported ? *model : imported;
        apply_basis(doc, record);
    }
}

bool render_bind_document(const scene::Project& project, const scene::Document& expanded, std::string_view what, const renderer::RenderSettings* settings, renderer::DrawBindings* draws) {
    renderer::Renderer* r = bound();
    if (r == nullptr) return false;
    std::string error;
    constexpr auto owner = renderer::Renderer::AssetOwner::Scenes;
    assets::Database* db = database(project.folder());
    const bool ok = db != nullptr ? renderer::bind_project_assets(*r, project, *db, expanded, error, settings, owner, {}, renderer::BindReads::All, draws)
                               : renderer::bind_project_assets(*r, project, expanded, error, settings, owner, {}, renderer::BindReads::All, draws);
    if (!ok) core::emit(core::Severity::Warning, "script-render", "assets of " + std::string(what) + ": " + error);
    return true;
}

void render_release_unused(const scene::AssetUsers& users) {
    if (renderer::Renderer* r = bound()) r->release_unused_assets(users);
}

void render_release_candidates(std::vector<std::uint64_t>& out) {
    if (renderer::Renderer* r = bound()) for (const std::uint64_t id : r->scene_asset_ids()) out.push_back(id);
}

namespace {

// a model mesh with a skin binds it too: an entity code made with a SkinnedMesh draws skinned, not in its bind pose
bool mesh_has_skin(assets::Database* db, std::uint64_t id) {
    if (db == nullptr) return false;
    assets::MeshSkin skin;
    std::string ignored;
    return assets::load_model_skin(*db, assets::AssetId{id}, skin, ignored, assets::AssetRequester::engine("renderer", "skin probe"));
}

bool waiting_for_model(std::uint64_t id, assets::detail::ImportWait& imports) {
    if (!core::on_frame_thread() || host().built_project) return false;
    auto* db = database(project_folder());
    if (!db) return false;
    const auto asset = db->resolve_id(assets::AssetId{id});
    auto record = db->find(asset);
    if (!record) record = db->find_subasset_owner(asset);
    if (!record || record->kind != assets::Kind::Model) return false;
    const assets::detail::ImportWait::Watch watch(imports);
    assets::AssetRecord ready;
    return !db->ensure_imported(record->id, ready) && imports.requested();
}

bool failed_import(std::uint64_t id) {
    auto& failures = store().failed_imports;
    const auto at = failures.find(id);
    if (at == failures.end()) return false;
    const auto* db = host().assets ? host().assets : store().db.get();
    if (core::on_frame_thread() && db && db->revision() == at->second) return true;
    failures.erase(at);
    return false;
}

bool postpone_bind(std::uint64_t id, renderer::Renderer::MissedAsset kind, bool script) {
    if (!core::on_frame_thread() || host().built_project) return false;
    auto& rebinds = store().rebinds;
    if (rebinds.contains(id) || failed_import(id)) return true;
    assets::detail::ImportWait imports;
    if (!waiting_for_model(id, imports)) return false;
    rebinds.emplace(id, Store::Rebind{std::move(imports), kind, script});
    return true;
}

// a mesh, material or volume profile a frame used unbound, bound again from the project for the scenes (Renderer::set_asset_binder)
bool render_rebind(renderer::Renderer& r, std::uint64_t id, renderer::Renderer::MissedAsset kind) {
    if (core::is_script_local_id(id)) return false;
    const std::lock_guard lock(services_mutex());
    if ((kind == renderer::Renderer::MissedAsset::Mesh || kind == renderer::Renderer::MissedAsset::Material) && postpone_bind(id, kind, false)) return false;
    const core::LoadWait held("an asset a frame missed");
    std::string error;
    const auto opened = run_project(error);
    if (!opened || host().renderer != &r) return false;
    scene::Project& project = *opened;
    const assets::KeepModels keep(store().kept_models);
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    const bool mesh = kind == renderer::Renderer::MissedAsset::Mesh, volume = kind == renderer::Renderer::MissedAsset::VolumeProfile, sprite = kind == renderer::Renderer::MissedAsset::Sprite;
    const bool cookie = kind == renderer::Renderer::MissedAsset::LightCookie, light_profile = kind == renderer::Renderer::MissedAsset::LightProfile;
    core::json::Object mr;
    mr.emplace_back(volume ? "profile" : mesh ? "mesh" : sprite ? "sprite" : cookie ? "cookie" : light_profile ? "profile" : "material", core::json::Value(std::string(hex)));
    scene::Document doc;
    scene::Entity& rebind = doc.create("rebind", scene::LocalId{});
    rebind.components[volume ? "Volume" : sprite ? "SpriteRenderer" : cookie || light_profile ? "Light" : "MeshRenderer"] = core::json::Value(std::move(mr));
    if (mesh && mesh_has_skin(database(project.folder()), id)) rebind.components["SkinnedMesh"] = core::json::Value(core::json::Object{});
    constexpr auto owner = renderer::Renderer::AssetOwner::Scenes;
    assets::Database* db = database(project.folder());
    const auto req = assets::AssetRequester::engine("renderer", volume ? "rebind VolumeProfile" : mesh ? "rebind Mesh" : sprite ? "rebind Sprite" : cookie ? "rebind LightCookie" : light_profile ? "rebind LightProfile" : "rebind Material");
    (void)(db != nullptr ? renderer::bind_project_assets(r, project, *db, doc, error, nullptr, owner, req) : renderer::bind_project_assets(r, project, doc, error, nullptr, owner, req));
    if (sprite) return r.sprite_binding(id) != nullptr || r.sprite_page_block(id) != 0;
    if (cookie) return r.light_cookie_bound(id);
    if (light_profile) return r.light_profile_bound(id);
    return volume ? r.volumes().profile(id) != nullptr : mesh ? r.mesh_parts_bound(id) : r.bound_material(id) != 0xFFFFFFFFu;
}

}  // namespace

namespace {

// a material asset of the project that no loaded scene binds (a data asset's material or skybox): loaded and bound by its id
void sync_missing_materials_cache() {
    Store& s = store();
    const assets::Database* db = host().assets != nullptr ? host().assets : s.db.get();
    const std::uint64_t rev = db != nullptr ? db->revision() : 0;
    if (db != s.missing_db || rev != s.missing_db_revision) {
        s.missing_materials.clear();
        s.missing_db = db;
        s.missing_db_revision = rev;
    }
}

void warn_foreign_local_binding(std::uint64_t id, std::string_view who, std::string_view kind) {
    if (!core::is_script_local_id(id)) return;
    const std::uint64_t ord = core::script_local_ordinal(id);
    if (ord != 0 && ord <= store().counter) return;
    if (store().foreign_local_warned.insert(id).second) {
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
        core::emit(core::Severity::Warning, "script-render", std::string(who) + " references script-local " + std::string(kind) + " id " + hex + " from another process; no " + std::string(kind) + " is available until game code assigns one");
    }
}

// Bound on this thread: in a run that awaits no asset, or for a result code needs in the same call.
bool bind_material_asset(renderer::Renderer& r, std::uint64_t id, std::string_view member = "Material.FromAsset") {
    if (core::is_script_local_id(id)) { warn_foreign_local_binding(id, member, "material"); return false; }
    const bool known = r.material_asset(id) != nullptr || r.graph_material_asset(id) != nullptr || r.skybox_bound(id);
    if (known && (!r.awaiting_assets() || r.asset_bound_now(id))) return true;
    sync_missing_materials_cache();
    const auto req = assets::AssetRequester::script(member);
    if (store().missing_materials.contains(id)) {
        if (assets::Database* db = host().assets != nullptr ? host().assets : store().db.get()) db->report_missing(assets::AssetId{id}, req);
        return false;
    }
    if (postpone_bind(id, renderer::Renderer::MissedAsset::Material, true)) return false;
    ++store().material_bind_attempts;
    const core::LoadWait held("a material a script binds at once", member);
    std::string error;
    const auto opened = run_project(error);
    if (!opened || host().renderer != &r) { store().missing_materials.insert(id); return false; }
    scene::Project& project = *opened;
    scene::Document doc;
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    core::json::Object mr;
    mr.emplace_back("material", core::json::Value(std::string(hex)));
    doc.create("material", scene::LocalId{}).components["MeshRenderer"] = core::json::Value(std::move(mr));
    assets::Database* db = database(project.folder());
    const bool ok = db != nullptr ? renderer::bind_project_assets(r, project, *db, doc, error, nullptr, renderer::Renderer::AssetOwner::Caller, req) : renderer::bind_project_assets(r, project, doc, error, nullptr, renderer::Renderer::AssetOwner::Caller, req);
    if (!ok && error.find("material asset missing:") == std::string::npos) core::emit(core::Severity::Warning, "script-render", "material asset " + std::string(hex) + ": " + error);
    const bool bound_now = r.material_asset(id) != nullptr || r.graph_material_asset(id) != nullptr || r.skybox_bound(id);
    if (!bound_now) store().missing_materials.insert(id);
    else r.note_synchronous_bind(id, member, host().prefab_streamer != nullptr && host().prefab_streamer->ahead_pending(id));
    return bound_now;
}

// the texture store's key of a texture id: a runtime or render texture's reference, else the project's texture asset (loaded)
std::string texture_key(renderer::Renderer& r, std::uint64_t id, std::string_view member = "RuntimeTexture.FromAsset", bool* refused = nullptr) {
    if (refused != nullptr) *refused = false;
    if (core::is_script_local_id(id)) {
        warn_foreign_local_binding(id, member, "texture");
        return renderer::Renderer::texture_reference(id);
    }
    if (r.texture_index(id) != 0 || r.runtime_texture(id) != nullptr || r.render_texture_size(id)[0] != 0) return renderer::Renderer::texture_reference(id);
    if (const auto it = store().asset_textures.find(id); it != store().asset_textures.end() && r.textures().find(it->second) != 0) return it->second;
    const auto req = assets::AssetRequester::script(member);
    if (store().missing_textures.contains(id)) {
        if (refused != nullptr && store().refused_textures.contains(id)) *refused = true;
        if (assets::Database* db = host().assets != nullptr ? host().assets : store().db.get()) db->report_missing(assets::AssetId{id}, req);
        return renderer::Renderer::texture_reference(id);
    }
    const std::string folder = project_folder();
    std::string error;
    assets::Database* db = database(folder);
    bool was_refused = false;
    const std::string reference = db != nullptr ? renderer::bind_texture_asset(r, *db, id, error, req, true, false, &was_refused) : std::string();
    if (!reference.empty()) return store().asset_textures[id] = reference;
    // a script texture the renderer adopts later keeps its own reference
    if (!store().textures.contains(id)) {
        store().missing_textures.insert(id);
        if (was_refused) {
            store().refused_textures.insert(id);
            if (refused != nullptr) *refused = true;
        }
        if (!store().looking_again && (db == nullptr || error.find("texture asset missing:") == std::string::npos))
            core::emit(core::Severity::Warning, "script-render", "texture " + assets::AssetId{id}.str() + ": " + (error.empty() ? std::string("no project") : error));
    }
    return renderer::Renderer::texture_reference(id);
}

}  // namespace

namespace {

void need_renderer(const char* what) {
    Store& s = store();
    if (s.warned) return;
    s.warned = true;
    core::emit(core::Severity::Error, "script-render", std::string(what) + " needs a renderer: this run has none bound (a headless run keeps meshes, textures and materials on the CPU)");
}

std::uint64_t local_id() {
    const std::uint64_t id = core::script_local_id(++store().counter);
    if (renderer::Renderer* r = staged()) r->note_local_object(id);
    made_by_owner(id);
    return id;
}

std::string describe_object(std::uint64_t id) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    if (const auto it = store().object_names.find(id); it != store().object_names.end() && !it->second.empty())
        return "'" + it->second + "' (" + hex + ")";
    if (renderer::Renderer* r = staged()) {
        const std::string_view rn = r->object_name(id);
        if (!rn.empty()) return "'" + std::string(rn) + "' (" + hex + ")";
    }
    return std::string(hex);
}

void render_set_object_name(std::uint64_t id, const char* name, std::uint32_t length) {
    if (id == 0) return;
    const std::string_view text = view(name, length);
    if (text.empty()) store().object_names.erase(id);
    else store().object_names[id] = std::string(text);
    if (renderer::Renderer* r = staged()) r->set_object_name(id, text);
}

// an imported mesh as a script reads it: a submesh per primitive, LOD 0's vertices, then each derived level's
// appended, its indices a LOD range of its submesh (a primitive with fewer levels repeats its last)
std::unique_ptr<DynamicMesh> read_asset_mesh(assets::Database& db, const assets::AssetRecord& record, std::string_view name) {
    std::vector<assets::MeshPrimitive> prims;
    core::Sha256 hash;
    std::string error;
    if (!assets::load_model_primitives(record, name, prims, hash, error)) return nullptr;
    std::vector<assets::MeshBlob> blobs(prims.size());
    std::size_t levels = 1;
    for (std::size_t i = 0; i < prims.size(); ++i) {
        if (!assets::derive_mesh(db.derivations(), prims[i], hash, assets::MeshTarget{}, blobs[i], error) || blobs[i].lods.empty()) {
            blobs[i].lods.clear();
            assets::LodLevel l;
            l.mesh = prims[i];
            blobs[i].lods.push_back(std::move(l));
        }
        levels = std::max(levels, blobs[i].lods.size());
    }
    std::vector<schema::Vec3> positions, normals;
    std::vector<schema::Vec4> tangents;
    std::vector<schema::Vec2> uv0, uv1, uv2, uv3;
    std::vector<schema::Color> colors;
    std::vector<std::vector<std::uint32_t>> indices(prims.size());
    std::vector<std::vector<renderer::LodRange>> ranges(prims.size());
    bool has_uv0 = false, has_uv1 = false, has_uv2 = false, has_uv3 = false;
    schema::Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (std::size_t i = 0; i < prims.size(); ++i) {
        has_uv0 = has_uv0 || !prims[i].uv0.empty();
        has_uv1 = has_uv1 || !prims[i].uv1.empty();
        has_uv2 = has_uv2 || !prims[i].uv2.empty();
        has_uv3 = has_uv3 || !prims[i].uv3.empty();
        const assets::MeshPrimitive& first = blobs[i].lods.front().mesh;
        lo = {std::min(lo.x, first.bounds_min.x), std::min(lo.y, first.bounds_min.y), std::min(lo.z, first.bounds_min.z)};
        hi = {std::max(hi.x, first.bounds_max.x), std::max(hi.y, first.bounds_max.y), std::max(hi.z, first.bounds_max.z)};
        for (const assets::LodLevel& level : blobs[i].lods) {
            const assets::MeshPrimitive& p = level.mesh;
            const auto base = static_cast<std::uint32_t>(positions.size());
            ranges[i].push_back(renderer::LodRange{static_cast<std::uint32_t>(indices[i].size()), static_cast<std::uint32_t>(p.indices.size())});
            for (const std::uint32_t k : p.indices) indices[i].push_back(base + k);
            for (std::size_t v = 0; v < p.positions.size(); ++v) {
                positions.push_back({p.positions[v].x, p.positions[v].y, p.positions[v].z});
                normals.push_back(v < p.normals.size() ? schema::Vec3{p.normals[v].x, p.normals[v].y, p.normals[v].z} : schema::Vec3{0, 1, 0});
                tangents.push_back(v < p.tangents.size() ? schema::Vec4{p.tangents[v].x, p.tangents[v].y, p.tangents[v].z, p.tangents[v].w} : schema::Vec4{1, 0, 0, 1});
                uv0.push_back(v < p.uv0.size() ? schema::Vec2{p.uv0[v].x, p.uv0[v].y} : schema::Vec2{});
                uv1.push_back(v < p.uv1.size() ? schema::Vec2{p.uv1[v].x, p.uv1[v].y} : schema::Vec2{});
                uv2.push_back(v < p.uv2.size() ? schema::Vec2{p.uv2[v].x, p.uv2[v].y} : schema::Vec2{});
                uv3.push_back(v < p.uv3.size() ? schema::Vec2{p.uv3[v].x, p.uv3[v].y} : schema::Vec2{});
                colors.push_back(v < p.colors.size() ? schema::Color{p.colors[v].x, p.colors[v].y, p.colors[v].z, p.colors[v].w} : schema::Color{1, 1, 1, 1});
            }
        }
        while (ranges[i].size() < levels) ranges[i].push_back(ranges[i].back());
    }
    auto m = std::make_unique<DynamicMesh>();
    (void)m->set_index_format(positions.size() > 65535 ? renderer::IndexFormat::UInt32 : renderer::IndexFormat::UInt16);
    if (!m->set_positions(positions)) return nullptr;
    m->set_submesh_count(static_cast<std::uint32_t>(prims.size()));
    for (std::size_t i = 0; i < prims.size(); ++i) if (!m->set_indices(indices[i], static_cast<std::uint32_t>(i))) return nullptr;
    (void)m->set_normals(normals);
    (void)m->set_tangents(tangents);
    (void)m->set_colors(colors);
    if (has_uv0) (void)m->set_uvs(0, uv0);
    if (has_uv1) (void)m->set_uvs(1, uv1);
    if (has_uv2) (void)m->set_uvs(2, uv2);
    if (has_uv3) (void)m->set_uvs(3, uv3);
    m->set_bounds(lo, hi);
    if (levels > 1) {
        m->set_lod_count(static_cast<std::uint32_t>(levels));
        for (std::size_t i = 0; i < prims.size(); ++i) (void)m->set_lods(static_cast<std::uint32_t>(i), ranges[i]);
    }
    return m;
}

DynamicMesh* asset_mesh(std::uint64_t id, std::string_view member = "Mesh.FromAsset") {
    if (core::is_script_local_id(id)) { warn_foreign_local_binding(id, member, "mesh"); return nullptr; }
    Store& s = store();
    if (const auto it = s.asset_meshes.find(id); it != s.asset_meshes.end()) return it->second.get();
    const std::string folder = project_folder();
    if (folder.empty()) return nullptr;
    assets::Database* db = database(folder);
    if (!db) return nullptr;

    if (!host().built_project && failed_import(id)) return nullptr;
    if (const auto waiting = s.mesh_reads.find(id); waiting != s.mesh_reads.end()) {
        auto& read = *waiting->second;
        if (read.done.load(std::memory_order_acquire)) {
            if (read.mesh) {
                auto ready = std::move(read.mesh);
                s.mesh_reads.erase(waiting);
                return (s.asset_meshes[id] = std::move(ready)).get();
            }
            if (db->revision() == read.revision && core::on_frame_thread()) return nullptr;
        } else if (core::on_frame_thread()) return nullptr;
        s.mesh_reads.erase(waiting);
    }
    const assets::AssetId mesh = db->resolve_id(assets::AssetId{id});
    const auto requester = assets::AssetRequester::script(member);
    assets::AssetRecord record;
    std::string name;
    assets::detail::ImportWait imports;
    std::shared_ptr<Store::MeshRead> read;
    if (core::on_frame_thread() && !host().built_project) {
        read = std::make_shared<Store::MeshRead>();
        imports.resume = [db, mesh, read](bool ok) {
            std::string part;
            if (ok) {
                const auto ready = db->lookup(mesh, &part);
                if (ready && ready->imported) read->mesh = read_asset_mesh(*db, *ready, part);
            }
            read->revision = db->revision();
            read->done.store(true, std::memory_order_release);
        };
    }
    const assets::detail::ImportWait::Watch watch(imports);
    if (!db->ensure_imported(mesh, record, &name, requester)) {
        if (record.in_flight && read) s.mesh_reads.emplace(id, std::move(read));
        else if (record.error.empty() && !db->awaits_import(mesh)) db->report_missing(mesh, requester);
        return nullptr;
    }
    const assets::KeepModels keep(s.kept_models);
    auto m = read_asset_mesh(*db, record, name);
    return m ? (s.asset_meshes[id] = std::move(m)).get() : nullptr;
}

// a material asset read without a renderer: its properties, keywords and textures
RuntimeMaterial* asset_material(std::uint64_t id, std::string_view member = "Material.FromAsset") {
    if (core::is_script_local_id(id)) { warn_foreign_local_binding(id, member, "material"); return nullptr; }
    Store& s = store();
    if (const auto it = s.asset_materials.find(id); it != s.asset_materials.end()) return &it->second.value;
    const auto keep = [&](RuntimeMaterial read) { return &s.asset_materials.emplace(id, Store::ReadMaterial{read, read}).first->second.value; };
    const std::string folder = project_folder();
    if (folder.empty() || id == 0) return nullptr;
    sync_missing_materials_cache();
    const auto req = assets::AssetRequester::script(member);
    if (s.missing_materials.contains(id)) {
        if (assets::Database* db = host().assets != nullptr ? host().assets : s.db.get()) db->report_missing(assets::AssetId{id}, req);
        return nullptr;
    }
    assets::Database* db = database(folder);
    if (db == nullptr) return nullptr;
    if (!host().built_project && failed_import(id)) return nullptr;
    if (const auto waiting = s.material_reads.find(id); waiting != s.material_reads.end()) {
        auto read = waiting->second;
        if (!read->done.load(std::memory_order_acquire)) {
            if (core::on_frame_thread()) return nullptr;
        } else if (read->result) {
            s.material_reads.erase(waiting);
            return keep(RuntimeMaterial(renderer::MaterialAsset::from_model_material(read->result->material, read->result->model_path)));
        } else if (db->revision() == read->revision && core::on_frame_thread()) return nullptr;
        s.material_reads.erase(waiting);
    }
    const auto rec = db->lookup(assets::AssetId{id}, nullptr, req);
    if (assets::ModelMaterial mm; rec == nullptr) {
        std::string why;
        assets::detail::ImportWait imports;
        std::shared_ptr<Store::MaterialRead> read;
        if (core::on_frame_thread() && !host().built_project) {
            read = std::make_shared<Store::MaterialRead>();
            imports.resume = [read, db, id](bool ok) {
                std::string error;
                if (ok && !assets::load_model_material(*db, assets::AssetId{id}, read->result.emplace(), error)) read->result.reset();
                read->revision = db->revision();
                read->done.store(true, std::memory_order_release);
            };
        }
        const assets::detail::ImportWait::Watch watch(imports);
        if (assets::load_model_material(*db, assets::AssetId{id}, mm, why, req))
            return keep(RuntimeMaterial(renderer::MaterialAsset::from_model_material(mm.material, mm.model_path)));
        if (imports.requested() && read) {
            s.material_reads.emplace(id, std::move(read));
            return nullptr;
        }
    }
    if (rec == nullptr || (!rec->path.ends_with(".material.json") && !rec->path.ends_with(".skybox.json"))) { s.missing_materials.insert(id); return nullptr; }
    const core::LoadWait held("a material's values code takes before it is bound", member);
    const std::string assets_dir = platform::join(folder, "assets");
    std::string text, error;
    core::json::Value v;
    core::json::ParseError perr;
    if (!platform::read_text(db->checked_file(rec->path), text) || !core::json::parse(text, v, perr)) { s.missing_materials.insert(id); return nullptr; }
    const core::json::Value* shader = v.find("shader");
    if (shader != nullptr && shader->type() == core::json::Type::String && shader->as_string() == "ShaderGraph") {
        const core::json::Value* graph = v.find("graph");
        if (graph == nullptr || graph->type() != core::json::Type::String) { s.missing_materials.insert(id); return nullptr; }
        auto source = std::make_shared<renderer::GraphMaterialSource>();
        source->assets_dir = assets_dir;
        source->guids = s.asset_material_guids->get(db->manifest_snapshot(), assets_dir);
        if (!source->load(db->checked_file(graph->as_string()), error)) {
            db->report_missing_reference(graph->as_string(), assets::AssetRequester::material_slot(rec->path, "graph"));
            s.missing_materials.insert(id);
            return nullptr;
        }
        return keep(RuntimeMaterial(std::move(source), std::move(v)));
    }
    renderer::MaterialAsset asset;
    if (!asset.from_json(v, error)) { s.missing_materials.insert(id); return nullptr; }
    return keep(RuntimeMaterial(asset));
}

// a runtime mesh made in code; never an asset mesh, which every reader of the asset shares
DynamicMesh* runtime_mesh(std::uint64_t id) {
    if (renderer::Renderer* r = staged()) if (DynamicMesh* m = r->dynamic_mesh(id)) return m;
    const auto it = store().meshes.find(id);
    return it != store().meshes.end() ? &it->second.second : nullptr;
}
DynamicMesh* mesh(std::uint64_t id, std::string_view member = "Mesh.FromAsset") {
    if (DynamicMesh* m = runtime_mesh(id)) return m;
    return id != 0 ? asset_mesh(id, member) : nullptr;
}

RuntimeTexture* texture(std::uint64_t id) {
    if (renderer::Renderer* r = staged()) if (RuntimeTexture* t = r->runtime_texture(id)) return t;
    const auto it = store().textures.find(id);
    return it != store().textures.end() && !it->second.render ? &it->second.texture : nullptr;
}
// a CPU write into a texture a staged draw names lets that draw land first, through the gate
void settle_draws(std::uint64_t id) {
    if (const renderer::Renderer* r = staged(); r != nullptr && r->texture_draws_staged(id)) (void)bound();
}

RuntimeMaterial* asset_material(std::uint64_t id, std::string_view member);

// A material code took, bound off the frame like a component's; true when it is bound already.
bool ask_material(renderer::Renderer& r, std::uint64_t id, std::string_view member) {
    sync_missing_materials_cache();
    const auto req = assets::AssetRequester::script(member);
    assets::Database* db = database(project_folder());
    if (db != nullptr) {
        std::string sub;
        if (store().missing_materials.contains(id)) { db->report_missing(assets::AssetId{id}, req); return false; }
        if (db->lookup(assets::AssetId{id}, &sub, req) == nullptr) { store().missing_materials.insert(id); return false; }
    }
    if (store().asked_materials.insert(id).second) r.pin_asset(id);
    return r.assets_visual_ready(0, std::span<const std::uint64_t>(&id, 1));
}

// A material asset's values given to a renderer that has not bound it; false for a sky or a decal, which keep none.
bool give_material_values(renderer::Renderer& r, std::uint64_t id, const RuntimeMaterial& read) {
    if (read.is_skybox() || (!read.is_graph() && read.asset().family() == renderer::MaterialFamily::Decal)) return false;
    const std::string key = assets::AssetId{id}.str();
    if (read.is_graph()) r.bind_graph_material_asset(id, std::make_shared<renderer::GraphMaterialSource>(*read.graph()), read.graph_material(), key);
    else r.bind_material_asset(id, key, read.asset());
    r.note_material_values(id);
    return true;
}

// A material asset's values for this call. Where assets come off the frame its one document is read here and the rest is asked for.
bool know_material(renderer::Renderer& r, std::uint64_t id, std::string_view member) {
    if (r.material_asset(id) != nullptr || r.graph_material_asset(id) != nullptr) return true;
    if (!r.awaiting_assets() || core::is_script_local_id(id))
        return r.material_asset_or_hurry(id) != nullptr || r.graph_material_asset_or_hurry(id) != nullptr || bind_material_asset(r, id, member);
    if (r.asset_bound_now(id)) return false;  // a sky or a decal holds no values here
    const RuntimeMaterial* read = asset_material(id, member);
    if (read == nullptr || !give_material_values(r, id, *read)) return false;
    store().asset_materials.erase(id);
    (void)ask_material(r, id, member);
    return true;
}

RuntimeMaterial* material(std::uint64_t id, std::string_view member = "Material.FromAsset") {
    if (renderer::Renderer* r = staged()) {
        if (RuntimeMaterial* m = r->runtime_material(id)) return m;
    }
    const auto it = store().materials.find(id);
    if (it != store().materials.end()) return &it->second;
    if (staged() != nullptr) {
        if (renderer::Renderer* b = bound(); b != nullptr) {
            if (RuntimeMaterial* m = b->asset_material_editable(id)) return m;
            if (id != 0 && !core::is_script_local_id(id)) {
                if (know_material(*b, id, member)) {
                    if (RuntimeMaterial* m = b->asset_material_editable(id)) return m;
                }
            }
        }
        return nullptr;
    }
    return asset_material(id, member);
}

bool material_read_ready(std::uint64_t id) {
    if (host().gate == nullptr || host().prefab_streamer == nullptr || !host().prefab_streamer->material_change_pending(id)) return true;
    ++store().stats.pending_material_reads;
    return false;
}

renderer::Renderer::AssetMaterialRead read_material(std::uint64_t id, std::string_view member) {
    if (renderer::Renderer* r = staged(); r != nullptr && id != 0 && !core::is_script_local_id(id)) {
        if (const RuntimeMaterial* m = r->runtime_material(id)) return {{}, m};
        if (!store().materials.contains(id) && material_read_ready(id)) {
            auto read = r->read_asset_material(id, &store().stats.material_registry_wait_ns);
            if (read.value != nullptr) return read;
        }
    }
    return {{}, material(id, member)};
}

renderer::PropertyBlock* property_block(std::uint64_t id) {
    if (renderer::Renderer* r = staged()) {
        if (renderer::PropertyBlock* b = r->property_block(id)) return b;
    }
    const auto it = store().property_blocks.find(id);
    return it != store().property_blocks.end() ? &it->second : nullptr;
}

// ---- meshes ----

std::uint64_t mesh_create(const char* name, std::uint32_t n) {
    const std::string_view label = view(name, n);
    const std::uint64_t id = local_id();
    if (!label.empty()) store().object_names[id] = std::string(label);
    if (renderer::Renderer* r = staged()) {
        (void)r->create_mesh(label, id);
        store().renderer_meshes.insert(id);
        return id;
    }
    store().meshes[id].first = std::string(label);
    return id;
}
void mesh_destroy(std::uint64_t id) {
    store().renderer_meshes.erase(id);
    store().object_names.erase(id);
    if (renderer::Renderer* r = bound(); r != nullptr && r->destroy_mesh(id)) return;
    store().meshes.erase(id);
}
template <typename T> std::span<const T> span_of(const void* data, std::uint32_t count) { return {static_cast<const T*>(data), data != nullptr ? count : 0u}; }
std::int32_t mesh_set(std::uint64_t id, std::uint32_t attribute, const void* data, std::uint32_t count, std::uint32_t submesh, std::int32_t keep_bounds) {
    DynamicMesh* m = mesh(id, "Mesh.Set");
    if (m == nullptr) return 0;
    switch (attribute) {
        case JAGE_MESH_POSITIONS: { const bool ok = m->set_positions(span_of<schema::Vec3>(data, count)); if (ok && keep_bounds == 0) m->recalculate_bounds(); return ok ? 1 : 0; }
        case JAGE_MESH_NORMALS: return m->set_normals(span_of<schema::Vec3>(data, count)) ? 1 : 0;
        case JAGE_MESH_TANGENTS: return m->set_tangents(span_of<schema::Vec4>(data, count)) ? 1 : 0;
        case JAGE_MESH_COLORS: return m->set_colors(span_of<schema::Color>(data, count)) ? 1 : 0;
        case JAGE_MESH_INDICES:
            if (submesh >= m->submesh_count()) m->set_submesh_count(submesh + 1);
            return m->set_indices(span_of<std::uint32_t>(data, count), submesh, keep_bounds == 0) ? 1 : 0;
        default:
            if (attribute >= JAGE_MESH_UV0 && attribute < JAGE_MESH_UV0 + DynamicMesh::kUvChannels) return m->set_uvs(attribute - JAGE_MESH_UV0, span_of<schema::Vec2>(data, count)) ? 1 : 0;
            if (attribute >= JAGE_MESH_UV4_0 && attribute < JAGE_MESH_UV4_0 + DynamicMesh::kUvChannels) return m->set_uvs4(attribute - JAGE_MESH_UV4_0, span_of<schema::Vec4>(data, count)) ? 1 : 0;
            return 0;
    }
}
template <typename T> std::uint32_t copy_span(std::span<const T> from, void* out, std::uint32_t cap) {
    if (out != nullptr) std::copy_n(from.begin(), std::min<std::size_t>(from.size(), cap), static_cast<T*>(out));
    return static_cast<std::uint32_t>(from.size());
}
std::uint32_t mesh_get(std::uint64_t id, std::uint32_t attribute, void* out, std::uint32_t cap, std::uint32_t submesh) {
    DynamicMesh* m = mesh(id, "Mesh.Get");
    if (m == nullptr) return 0;
    switch (attribute) {
        case JAGE_MESH_POSITIONS: return copy_span(m->positions(), out, cap);
        case JAGE_MESH_NORMALS: return copy_span(m->normals(), out, cap);
        case JAGE_MESH_TANGENTS: return copy_span(m->tangents(), out, cap);
        case JAGE_MESH_COLORS: return copy_span(m->colors(), out, cap);
        case JAGE_MESH_INDICES: return copy_span(m->indices(submesh), out, cap);
        default:
            if (attribute >= JAGE_MESH_UV0 && attribute < JAGE_MESH_UV0 + DynamicMesh::kUvChannels) return copy_span(m->uvs(attribute - JAGE_MESH_UV0), out, cap);
            if (attribute >= JAGE_MESH_UV4_0 && attribute < JAGE_MESH_UV4_0 + DynamicMesh::kUvChannels) return copy_span(m->uvs4(attribute - JAGE_MESH_UV4_0), out, cap);
            return 0;
    }
}
std::int32_t mesh_info(std::uint64_t id, JageMeshInfo* out) {
    if (out == nullptr) return 0;
    *out = JageMeshInfo{};
    if (DynamicMesh* m = mesh(id, "Mesh.Info")) {
        out->vertex_count = m->vertex_count();
        out->submesh_count = m->submesh_count();
        out->index_format = static_cast<std::uint32_t>(m->index_format());
        out->readable = m->readable() ? 1 : 0;
        const schema::Vec3 lo = m->bounds_min(), hi = m->bounds_max();
        out->min_x = lo.x; out->min_y = lo.y; out->min_z = lo.z;
        out->max_x = hi.x; out->max_y = hi.y; out->max_z = hi.z;
        for (std::uint32_t c = 0; c < DynamicMesh::kUvChannels; ++c) if (!m->uvs(c).empty()) out->uv_channels |= 1u << c;
        out->attributes = (m->normals().empty() ? 0u : 1u) | (m->tangents().empty() ? 0u : 2u) | (m->colors().empty() ? 0u : 4u);
        for (const renderer::VertexElement& e : m->vertex_layout()) {
            if (e.attribute == renderer::VertexAttribute::Normal) out->attributes |= 1u;
            else if (e.attribute == renderer::VertexAttribute::Tangent) out->attributes |= 2u;
            else if (e.attribute == renderer::VertexAttribute::Color) out->attributes |= 4u;
            else if (e.attribute >= renderer::VertexAttribute::TexCoord0) out->uv_channels |= 1u << (static_cast<std::uint32_t>(e.attribute) - static_cast<std::uint32_t>(renderer::VertexAttribute::TexCoord0));
        }
        out->vertex_version = m->vertex_version();
        out->index_version = m->index_version();
        out->lod_count = m->lod_count();
        out->lod_slope = m->lod_curve().slope;
        out->lod_bias = m->lod_curve().bias;
        return 1;
    }
    if (core::on_frame_thread() && (store().mesh_reads.contains(id) || store().failed_imports.contains(id))) return 0;
    schema::Vec3 lo{}, hi{};
    if (renderer::Renderer* r = bound(); r != nullptr && r->mesh_bounds(id, lo, hi)) {
        out->submesh_count = r->mesh_part_count(id);
        out->min_x = lo.x; out->min_y = lo.y; out->min_z = lo.z;
        out->max_x = hi.x; out->max_y = hi.y; out->max_z = hi.z;
        return 1;
    }
    return 0;
}
std::int32_t mesh_configure(std::uint64_t id, std::uint32_t format, std::uint32_t submeshes, const float* bounds) {
    DynamicMesh* m = mesh(id);
    if (m == nullptr) return 0;
    // an unchanged format and count write nothing: the bounds of a released mesh change without a refill
    const renderer::IndexFormat wanted = format == 1 ? renderer::IndexFormat::UInt32 : renderer::IndexFormat::UInt16;
    bool ok = wanted == m->index_format() || m->set_index_format(wanted);
    if (submeshes != 0 && submeshes != m->submesh_count()) m->set_submesh_count(submeshes);
    if (bounds != nullptr) m->set_bounds({bounds[0], bounds[1], bounds[2]}, {bounds[3], bounds[4], bounds[5]});
    return ok ? 1 : 0;
}
std::int32_t mesh_recalculate(std::uint64_t id, std::uint32_t what) {
    DynamicMesh* m = mesh(id);
    if (m == nullptr) return 0;
    bool ok = true;
    if ((what & JAGE_MESH_BOUNDS) != 0) m->recalculate_bounds();
    if ((what & JAGE_MESH_NORMALS_FROM_FACES) != 0) ok = m->recalculate_normals() && ok;
    if ((what & JAGE_MESH_TANGENTS_FROM_UV) != 0) ok = m->recalculate_tangents() && ok;
    return ok ? 1 : 0;
}
void mesh_clear(std::uint64_t id) { if (DynamicMesh* m = mesh(id)) m->clear(); }
void mesh_set_lod_count(std::uint64_t id, std::uint32_t count) { if (DynamicMesh* m = mesh(id)) m->set_lod_count(count); }
std::int32_t mesh_set_lods(std::uint64_t id, std::uint32_t submesh, const std::uint32_t* ranges, std::uint32_t count) {
    DynamicMesh* m = mesh(id);
    if (m == nullptr || (ranges == nullptr && count != 0)) return 0;
    std::vector<renderer::LodRange> r(count);
    for (std::uint32_t i = 0; i < count; ++i) r[i] = renderer::LodRange{ranges[i * 2], ranges[i * 2 + 1]};
    return m->set_lods(submesh, r) ? 1 : 0;
}
std::uint32_t mesh_lods(std::uint64_t id, std::uint32_t submesh, std::uint32_t* out, std::uint32_t cap) {
    DynamicMesh* m = mesh(id);
    if (m == nullptr) return 0;
    const std::span<const renderer::LodRange> r = m->lods(submesh);
    for (std::size_t i = 0; i < r.size() && i < cap && out != nullptr; ++i) { out[i * 2] = r[i].start; out[i * 2 + 1] = r[i].count; }
    return static_cast<std::uint32_t>(r.size());
}
void mesh_set_lod_curve(std::uint64_t id, float slope, float bias) { if (DynamicMesh* m = mesh(id)) m->set_lod_curve(renderer::LodCurve{slope, bias}); }

// ---- packed vertex streams, the release and draws without entities ----

std::int32_t mesh_set_vertex_stream(std::uint64_t id, const std::uint8_t* layout, std::uint32_t elements, const void* data, std::uint32_t vertex_count, std::uint32_t bytes) {
    DynamicMesh* m = mesh(id);
    if (m == nullptr || layout == nullptr || elements == 0 || elements > 12) return 0;
    renderer::VertexElement list[12];
    for (std::uint32_t i = 0; i < elements; ++i) {
        if (layout[i * 3] > 11 || layout[i * 3 + 1] > 5) return 0;
        list[i] = renderer::VertexElement{static_cast<renderer::VertexAttribute>(layout[i * 3]), static_cast<renderer::VertexFormat>(layout[i * 3 + 1]), layout[i * 3 + 2]};
    }
    return m->set_vertex_stream(std::span<const renderer::VertexElement>(list, elements), vertex_count, std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(data), data != nullptr ? bytes : 0u)) ? 1 : 0;
}
std::int32_t mesh_release(std::uint64_t id) {
    DynamicMesh* m = mesh(id);
    if (m == nullptr || store().asset_meshes.contains(id)) return 0;
    m->release_after_upload();
    return 1;
}
std::uint64_t mesh_submesh(std::uint64_t id, std::uint32_t submesh) { return renderer::Renderer::submesh_id(id, submesh); }

// What voxel_mesh keeps per calling thread between calls; a grid or mesh past these sizes is not kept.
constexpr std::size_t kVoxelKeepVoxels = std::size_t{1} << 20, kVoxelKeepVertices = std::size_t{1} << 18;
struct VoxelWork {
    assets::VoxModel model;
    assets::VoxGrid full, blocks;
    assets::VoxScratch scratch;
    assets::MeshPrimitive surface;
    std::vector<std::pair<std::uint8_t, assets::MeshPrimitive>> glowing;
    std::vector<schema::Vec3> positions, normals;
    std::vector<schema::Color> colors;
    std::vector<std::vector<std::uint32_t>> indices;
    [[nodiscard]] bool large() const noexcept { return model.voxels.capacity() > kVoxelKeepVoxels || full.voxels.capacity() > kVoxelKeepVoxels || positions.capacity() > kVoxelKeepVertices || surface.positions.capacity() > kVoxelKeepVertices; }
};
struct VoxelTrim {
    VoxelWork& work;
    ~VoxelTrim() { if (work.large()) work = VoxelWork{}; }
};

// The importer's mesher on a grid built in code (manual chapter 10): submesh 0 is the surface, then one submesh per glowing colour, in colour order.
// The meshing runs on the caller's thread outside the services' lock; the lock covers the look-ups of the mesh and the upload into it.
std::int32_t voxel_mesh(std::uint64_t id, const std::uint32_t* size, const std::uint8_t* voxels, std::uint32_t count, const std::uint32_t* palette, const std::uint8_t* glow, const float* options, std::uint32_t flags, std::uint32_t lod, std::uint8_t* glowing) {
    if (size == nullptr || palette == nullptr || options == nullptr || lod > 2 || (count != 0 && voxels == nullptr) || (flags & ~3u) != 0) return 0;
    for (int axis = 0; axis < 3; ++axis) if (size[axis] < 1 || size[axis] > assets::kVoxMaxSize) return 0;
    const auto within = [](float v, float lo, float hi) { return v >= lo && v <= hi; };
    if (!within(options[0], 1e-6f, 1e4f) || !within(options[1], 0.0f, 1.0f) || !within(options[2], 0.0f, 256.0f)) return 0;
    {
        const std::lock_guard lock(services_mutex());
        if (runtime_mesh(id) == nullptr) return 0;
    }
    thread_local VoxelWork work;
    const VoxelTrim trim{work};
    std::copy(size, size + 3, work.model.size);
    work.model.voxels.clear();
    for (std::uint32_t i = 0; i < count; ++i) {
        const assets::VoxVoxel v{voxels[i * 4], voxels[i * 4 + 1], voxels[i * 4 + 2], voxels[i * 4 + 3]};
        if (v.x >= size[0] || v.y >= size[1] || v.z >= size[2] || v.index == 0) return 0;
        work.model.voxels.push_back(v);
    }
    assets::vox_grid(work.model, work.full, work.scratch);
    const assets::VoxGrid* grid = &work.full;
    if (lod != 0) {
        assets::vox_downsample(work.full, 1u << lod, work.blocks, work.scratch);
        grid = &work.blocks;
    }
    assets::VoxMeshOptions o;
    o.voxel_size = options[0];
    o.ao_strength = options[1];
    o.bounds_padding = options[2];
    o.ao = (flags & 1u) != 0;
    o.greedy = (flags & 2u) != 0;
    o.factor = 1u << lod;
    o.full = {size[0], size[1], size[2]};
    if (glow != nullptr) for (std::size_t i = 1; i < 256; ++i) o.glow[i] = glow[i] != 0;
    if (!assets::mesh_vox_grid(*grid, std::span<const std::uint32_t>(palette, 256), o, work.surface, work.glowing, nullptr, &work.scratch)) return 0;
    const std::size_t parts = work.glowing.size() + 1;
    const auto part = [](std::size_t k) -> const assets::MeshPrimitive& { return k == 0 ? work.surface : work.glowing[k - 1].second; };
    std::size_t vertices = 0;
    for (std::size_t k = 0; k < parts; ++k) vertices += part(k).positions.size();
    work.positions.clear();
    work.normals.clear();
    work.colors.clear();
    work.positions.reserve(vertices);
    work.normals.reserve(vertices);
    work.colors.reserve(vertices);
    if (work.indices.size() < parts) work.indices.resize(parts);
    schema::Vec3 lo{0, 0, 0}, hi{0, 0, 0};
    bool any = false;
    for (std::size_t k = 0; k < parts; ++k) {
        const assets::MeshPrimitive& p = part(k);
        const auto base = static_cast<std::uint32_t>(work.positions.size());
        for (std::size_t i = 0; i < p.positions.size(); ++i) {
            work.positions.push_back({p.positions[i].x, p.positions[i].y, p.positions[i].z});
            work.normals.push_back({p.normals[i].x, p.normals[i].y, p.normals[i].z});
            work.colors.push_back({p.colors[i].x, p.colors[i].y, p.colors[i].z, p.colors[i].w});
        }
        work.indices[k].clear();
        for (const std::uint32_t index : p.indices) work.indices[k].push_back(base + index);
        if (p.positions.empty()) continue;
        lo = any ? schema::Vec3{std::min(lo.x, p.bounds_min.x), std::min(lo.y, p.bounds_min.y), std::min(lo.z, p.bounds_min.z)} : schema::Vec3{p.bounds_min.x, p.bounds_min.y, p.bounds_min.z};
        hi = any ? schema::Vec3{std::max(hi.x, p.bounds_max.x), std::max(hi.y, p.bounds_max.y), std::max(hi.z, p.bounds_max.z)} : schema::Vec3{p.bounds_max.x, p.bounds_max.y, p.bounds_max.z};
        any = true;
    }
    const std::lock_guard lock(services_mutex());
    DynamicMesh* m = runtime_mesh(id);
    if (m == nullptr) return 0;
    m->clear();
    if (!m->set_index_format(vertices > 65535 ? renderer::IndexFormat::UInt32 : renderer::IndexFormat::UInt16)) return 0;
    m->set_submesh_count(static_cast<std::uint32_t>(parts));
    if (!m->set_positions(work.positions) || !m->set_normals(work.normals) || !m->set_colors(work.colors)) return 0;
    for (std::size_t k = 0; k < parts; ++k) if (!m->set_indices(work.indices[k], static_cast<std::uint32_t>(k), false)) return 0;
    m->set_bounds(lo, hi);
    if (glowing != nullptr) for (std::size_t k = 0; k + 1 < parts; ++k) glowing[k] = work.glowing[k].first;
    return static_cast<std::int32_t>(parts);
}

renderer::DrawParams draw_params(const JageDrawParams& p) {
    renderer::DrawParams d;
    d.mesh = p.mesh; d.submesh = p.submesh; d.material = p.material; d.property_block = p.property_block;
    d.layers = p.layers;
    d.shadow_casting_mode = static_cast<renderer::ShadowCastingMode>(std::min<std::uint32_t>(p.shadow_casting_mode, 3));
    d.has_bounds = p.has_bounds != 0;
    d.bounds_min = {p.min_x, p.min_y, p.min_z}; d.bounds_max = {p.max_x, p.max_y, p.max_z};
    d.sorting_layer = p.sorting_layer;
    d.order_in_layer = static_cast<std::int16_t>(std::clamp<std::int32_t>(p.order_in_layer, -32768, 32767));
    return d;
}
// a material asset named by a draw binds on its first use, as a renderer component's does when its scene loads: that one use takes the gate
// where assets come off the frame a queued draw waits for its material, and one into a texture (`at_once`) binds it now
void bind_draw_material(renderer::Renderer& r, std::uint64_t material, std::string_view requester, bool at_once = false) {
    if (r.awaiting_assets() && (!core::is_script_local_id(material) || r.runtime_material(material) != nullptr)) {
        if (const std::uint64_t source = at_once ? r.unbound_source(material) : 0; source != 0) { gate(); (void)bind_material_asset(r, source, requester); }
        return;
    }
    if (material == 0 || r.runtime_material(material) != nullptr) return;
    if (core::is_script_local_id(material)) { warn_foreign_local_binding(material, requester, "material"); return; }
    if (!store().draw_materials.insert(material).second) return;
    gate();
    if (r.bound_material(material) != 0xFFFFFFFFu) return;
    (void)bind_material_asset(r, material, requester);
}
void draw_mesh(const JageDrawParams* params, const float* worlds, std::uint32_t count, const std::uint32_t* user_values) {
    renderer::Renderer* r = staged();
    if (r == nullptr || params == nullptr || worlds == nullptr || count == 0) return;
    bind_draw_material(*r, params->material, "Graphics.DrawMesh");
    std::vector<renderer::Mat4> m(count);
    for (std::uint32_t i = 0; i < count; ++i) std::memcpy(m[i].m, worlds + static_cast<std::size_t>(i) * 16, 64);
    r->draw_mesh_instanced(draw_params(*params), m, std::span<const std::uint32_t>(user_values, user_values != nullptr ? count : 0u));
}
std::int32_t draw_mesh_indirect(const JageDrawParams* params, std::uint64_t buffer, const std::uint32_t* commands, std::uint32_t count, const float* world, const float* bounds) {
    renderer::Renderer* r = staged();
    if (r == nullptr || params == nullptr || commands == nullptr || count == 0) return 0;
    bind_draw_material(*r, params->material, "Graphics.DrawMeshIndirect");
    std::vector<renderer::IndirectCommand> list(count);
    for (std::uint32_t i = 0; i < count; ++i) list[i] = renderer::IndirectCommand{commands[i * 5], commands[i * 5 + 1], commands[i * 5 + 2], commands[i * 5 + 3], commands[i * 5 + 4]};
    renderer::Mat4 w;
    if (world != nullptr) std::memcpy(w.m, world, 64);
    std::vector<renderer::DrawBounds> boxes(bounds != nullptr ? count : 0u);
    for (std::size_t i = 0; i < boxes.size(); ++i) boxes[i] = renderer::DrawBounds{{bounds[i * 6], bounds[i * 6 + 1], bounds[i * 6 + 2]}, {bounds[i * 6 + 3], bounds[i * 6 + 4], bounds[i * 6 + 5]}};
    return r->draw_mesh_indirect(draw_params(*params), buffer, list, w, boxes) ? 1 : 0;
}
std::uint64_t draw_buffer_create(const char* name, std::uint32_t n, std::uint32_t count, std::uint32_t stride) {
    renderer::Renderer* r = bound();
    const std::uint64_t id = r != nullptr ? r->create_draw_buffer(view(name, n), count, stride) : 0;
    made_by_owner(id);
    return id;
}
std::int32_t draw_buffer_set(std::uint64_t buffer, std::uint32_t first, const void* data, std::uint32_t bytes) {
    if (data == nullptr && bytes != 0) return 0;
    const bool stage = host().gate != nullptr;
    renderer::Renderer* r = stage ? staged() : bound();
    return r != nullptr && r->set_draw_buffer_data(buffer, first, {static_cast<const std::uint8_t*>(data), bytes}, stage) ? 1 : 0;
}
void draw_buffer_destroy(std::uint64_t buffer) { if (renderer::Renderer* r = bound()) (void)r->destroy_draw_buffer(buffer); }

// ---- textures ----

renderer::TextureFormat format_of(std::uint32_t format) {
    return format < std::size(renderer::texture_layouts) ? static_cast<renderer::TextureFormat>(format) : renderer::TextureFormat::RGBA8;
}
std::uint64_t texture_create(const char* name, std::uint32_t n, std::uint32_t w, std::uint32_t h, std::uint32_t format, std::int32_t linear, std::int32_t mips) {
    const auto f = format_of(format);
    if (w == 0 || h == 0) return 0;
    const std::string_view label = view(name, n);
    const std::uint64_t id = local_id();
    if (!label.empty()) store().object_names[id] = std::string(label);
    if (renderer::Renderer* r = bound()) {
        if (r->create_texture(label, w, h, f, linear != 0, mips != 0, id) == 0) { store().object_names.erase(id); return 0; }
        store().renderer_textures.insert(id);
        return id;
    }
    LocalTexture& t = store().textures[id];
    t.texture = RuntimeTexture(w, h, f, linear != 0);
    t.mip_chain = mips != 0;
    return id;
}
std::uint64_t render_texture_create_format(const char* name, std::uint32_t n, std::uint32_t w, std::uint32_t h, std::uint32_t format) {
    if (format >= std::size(renderer::texture_layouts)) return 0;
    if (w == 0 || h == 0) return 0;
    const std::string_view label = view(name, n);
    const std::uint64_t id = local_id();
    if (!label.empty()) store().object_names[id] = std::string(label);
    if (renderer::Renderer* r = bound()) {
        if (r->create_render_texture(label, w, h, format_of(format), id) == 0) { store().object_names.erase(id); return 0; }
        store().render_textures[id] = {w, h};
        return id;
    }
    LocalTexture& t = store().textures[id];
    t.render = true;
    t.render_format = format_of(format);
    t.width = w;
    t.height = h;
    return id;
}
std::uint64_t render_texture_create(const char* name, std::uint32_t n, std::uint32_t w, std::uint32_t h) {
    return render_texture_create_format(name, n, w, h, JAGE_TEXTURE_RGBA_FLOAT);
}
std::uint32_t texture_info_gpu_format(std::uint64_t id, char* out, std::uint32_t capacity) {
    renderer::Renderer* r = bound();
    if (r == nullptr || id == 0) return 0;
    auto format = r->textures().format(renderer::Renderer::texture_reference(id));
    if (format == rhi::Format::Unknown) {
        const auto it = store().asset_textures.find(id);
        if (it == store().asset_textures.end()) return 0;
        format = r->textures().format(it->second);
    }
    return format == rhi::Format::Unknown ? 0u : TextOutput{out, capacity}.copy(rhi::format_name(format));
}
void texture_destroy(std::uint64_t id) {
    store().render_textures.erase(id);
    store().renderer_textures.erase(id);
    store().object_names.erase(id);
    if (renderer::Renderer* r = bound(); r != nullptr && r->destroy_texture(id)) return;
    store().textures.erase(id);
}
std::int32_t texture_info(std::uint64_t id, JageTextureInfo* out) {
    if (out == nullptr) return 0;
    *out = JageTextureInfo{};
    if (RuntimeTexture* t = texture(id)) {
        out->width = t->width();
        out->height = t->height();
        out->format = static_cast<std::uint32_t>(t->format());
        out->linear = t->linear() ? 1 : 0;
        out->filter = static_cast<std::uint32_t>(t->sampler.filter);
        out->wrap_u = static_cast<std::uint32_t>(t->sampler.wrap_u);
        out->wrap_v = static_cast<std::uint32_t>(t->sampler.wrap_v);
        out->anisotropy = t->sampler.aniso;
        const auto local = store().textures.find(id);
        out->mip_chain = local != store().textures.end() ? (local->second.mip_chain ? 1 : 0) : (staged() != nullptr && staged()->texture_mip_chain(id) ? 1 : 0);
        out->kind = JAGE_TEXTURE_RUNTIME;
        return 1;
    }
    if (renderer::Renderer* r = bound()) {
        const auto size = r->render_texture_size(id);
        if (size[0] != 0) {
            assets::SamplerSettings rs;
            rs.wrap_u = rs.wrap_v = rs.wrap_w = assets::TextureWrap::Clamp;
            (void)r->render_texture_sampler(id, rs);
            out->width = size[0];
            out->height = size[1];
            out->format = static_cast<std::uint32_t>(r->render_texture_format(id));
            out->linear = 1;
            out->filter = static_cast<std::uint32_t>(rs.filter);
            out->wrap_u = static_cast<std::uint32_t>(rs.wrap_u);
            out->wrap_v = static_cast<std::uint32_t>(rs.wrap_v);
            out->anisotropy = rs.aniso;
            out->kind = JAGE_TEXTURE_RENDER;
            return 1;
        }
        std::string key;
        if (const auto ait = store().asset_textures.find(id); ait != store().asset_textures.end() && r->textures().find(ait->second) != 0) key = ait->second;
        else if (id != 0 && !core::is_script_local_id(id) && !store().textures.contains(id) && !asset_file(id).empty()) key = texture_key(*r, id);
        if (!key.empty() && r->textures().find(key) != 0) {
            const auto sz = r->textures().size(key);
            const assets::SamplerSettings ss = r->textures().has_sampler_settings(key) ? r->textures().sampler_settings(key) : assets::SamplerSettings{};
            out->width = sz[0];
            out->height = sz[1];
            out->format = JAGE_TEXTURE_RGBA8;
            const auto format = r->textures().format(key);
            for (std::uint32_t i = 0; i < std::size(renderer::texture_layouts); ++i) {
                if (renderer::texture_layouts[i].storage == format) out->format = i;
            }
            out->linear = format == rhi::Format::RGBA8Srgb ? 0u : 1u;
            out->filter = static_cast<std::uint32_t>(ss.filter);
            out->wrap_u = static_cast<std::uint32_t>(ss.wrap_u);
            out->wrap_v = static_cast<std::uint32_t>(ss.wrap_v);
            out->anisotropy = ss.aniso;
            out->mip_chain = r->textures().mip_count(key) > 1 ? 1 : 0;
            out->kind = JAGE_TEXTURE_RUNTIME;
            return 1;
        }
    }
    const auto it = store().textures.find(id);
    if (it == store().textures.end() || !it->second.render) return 0;
    out->width = it->second.width;
    out->height = it->second.height;
    out->format = static_cast<std::uint32_t>(it->second.render_format);
    out->linear = 1;
    out->filter = static_cast<std::uint32_t>(it->second.render_sampler.filter);
    out->wrap_u = static_cast<std::uint32_t>(it->second.render_sampler.wrap_u);
    out->wrap_v = static_cast<std::uint32_t>(it->second.render_sampler.wrap_v);
    out->anisotropy = it->second.render_sampler.aniso;
    out->kind = JAGE_TEXTURE_RENDER;
    return 1;
}
std::int32_t texture_set_sampler(std::uint64_t id, std::uint32_t filter, std::uint32_t wrap_u, std::uint32_t wrap_v, std::uint32_t aniso) {
    if (filter > 2 || wrap_u > 3 || wrap_v > 3 || aniso > 16) {
        core::emit(core::Severity::Error, "script-render", "texture sampler: invalid state for texture " + describe_object(id) + " (filter " + std::to_string(filter) + ", wrap_u " + std::to_string(wrap_u) + ", wrap_v " + std::to_string(wrap_v) + ", anisotropy " + std::to_string(aniso) + ")");
        return 0;
    }
    auto apply_fields = [&](assets::SamplerSettings& s) {
        s.filter = static_cast<assets::TextureFilter>(filter);
        s.wrap_u = static_cast<assets::TextureWrap>(wrap_u);
        s.wrap_v = static_cast<assets::TextureWrap>(wrap_v);
        s.aniso = aniso;
    };
    if (renderer::Renderer* r = bound()) {
        if (RuntimeTexture* rt = r->runtime_texture(id)) {
            assets::SamplerSettings s = rt->sampler;
            apply_fields(s);
            return r->set_texture_sampler(id, s) ? 1 : 0;
        }
        assets::SamplerSettings rs;
        if (r->render_texture_sampler(id, rs)) {
            apply_fields(rs);
            return r->set_texture_sampler(id, rs) ? 1 : 0;
        }
        std::string key;
        if (const auto ait = store().asset_textures.find(id); ait != store().asset_textures.end() && r->textures().find(ait->second) != 0) key = ait->second;
        else if (id != 0 && !core::is_script_local_id(id) && !store().textures.contains(id) && !asset_file(id).empty()) key = texture_key(*r, id);
        if (!key.empty() && r->textures().find(key) != 0) {
            assets::SamplerSettings s = r->textures().has_sampler_settings(key) ? r->textures().sampler_settings(key) : assets::SamplerSettings{};
            apply_fields(s);
            return r->set_texture_sampler(key, s) ? 1 : 0;
        }
    }
    if (RuntimeTexture* t = texture(id)) {
        apply_fields(t->sampler);
        t->touch();
        return 1;
    }
    if (const auto it = store().textures.find(id); it != store().textures.end() && it->second.render) {
        apply_fields(it->second.render_sampler);
        return 1;
    }
    core::emit(core::Severity::Warning, "script-render", "texture sampler: unknown texture " + describe_object(id));
    return 0;
}
std::int32_t texture_pixels(std::uint64_t id, std::int32_t write, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, void* data, std::uint32_t format) {
    if (write != 0) settle_draws(id);
    RuntimeTexture* t = texture(id);
    if (t == nullptr || data == nullptr || x > t->width() || y > t->height() || w > t->width() - x || h > t->height() - y) return 0;
    const bool whole = x == 0 && y == 0 && w == t->width() && h == t->height();
    const std::size_t n = static_cast<std::size_t>(w) * h;
    if (format == JAGE_PIXELS_RAW) {
        const std::size_t stride = renderer::texture_layout(t->format()).bytes;
        auto* bytes = static_cast<std::uint8_t*>(data);
        for (std::uint32_t row = 0; row < h; ++row) {
            auto* p = bytes + static_cast<std::size_t>(row) * w * stride;
            if (write != 0) {
                if (!t->set_raw_row(x, y + row, {p, w * stride})) return 0;
            } else std::memcpy(p, t->bytes().data() + (static_cast<std::size_t>(y + row) * t->width() + x) * stride, w * stride);
        }
        return 1;
    }
    if (format == JAGE_PIXELS_COLOR32) {
        auto* px = static_cast<renderer::Color32*>(data);
        if (write != 0) return t->set_pixels32(x, y, w, h, std::span<const renderer::Color32>(px, n)) ? 1 : 0;
        if (write == 0 && whole) { const std::vector<renderer::Color32> all = t->get_pixels32(); std::copy(all.begin(), all.end(), px); return 1; }
        for (std::uint32_t row = 0; row < h; ++row)
            for (std::uint32_t col = 0; col < w; ++col) {
                const schema::Color v = t->get_pixel(x + col, y + row);
                auto q = [](float f) { return static_cast<std::uint8_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
                px[static_cast<std::size_t>(row) * w + col] = renderer::Color32{q(v.r), q(v.g), q(v.b), q(v.a)};
            }
        return 1;
    }
    if (format != JAGE_PIXELS_COLOR) return 0;
    auto* px = static_cast<schema::Color*>(data);
    if (write != 0) return t->set_pixels(x, y, w, h, std::span<const schema::Color>(px, n)) ? 1 : 0;
    const std::vector<schema::Color> block = t->get_pixels(x, y, w, h);
    std::copy(block.begin(), block.end(), px);
    return 1;
}
std::int32_t texture_resize(std::uint64_t id, std::uint32_t w, std::uint32_t h, std::uint32_t format) {
    settle_draws(id);
    RuntimeTexture* t = texture(id);
    if (t == nullptr || w == 0 || h == 0) return 0;
    const assets::SamplerSettings sampler = t->sampler;
    RuntimeTexture resized(w, h, format_of(format), t->linear());
    resized.continue_versions(*t);
    *t = std::move(resized);
    t->sampler = sampler;
    t->mark_cleared();  // a GPU texture of the same size takes the fill at the next apply
    return 1;
}
std::int32_t texture_apply(std::uint64_t id) {
    if (renderer::Renderer* r = bound(); r != nullptr && r->runtime_texture(id) != nullptr) return r->apply_texture(id) ? 1 : 0;
    RuntimeTexture* t = texture(id);
    if (t == nullptr) return 0;
    t->touch();
    return 1;
}
// an upload names the binding of the renderer it was staged on above its serial there
constexpr std::uint64_t kUploadSerialBits = 40, kUploadSerialMask = (std::uint64_t{1} << kUploadSerialBits) - 1;
std::uint64_t texture_apply_block(std::uint64_t id, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    if (renderer::Renderer* r = bound(); r != nullptr && r->runtime_texture(id) != nullptr) {
        if (!(w == 0 || h == 0 ? r->apply_texture(id) : r->apply_texture(id, renderer::TextureRect{x, y, w, h}))) return 0;
        return (store().upload_binding << kUploadSerialBits) | (r->texture_uploads_requested() & kUploadSerialMask);
    }
    RuntimeTexture* t = texture(id);
    if (t == nullptr) return 0;
    t->touch();
    return (store().upload_binding + 1) << kUploadSerialBits;  // no renderer holds it: done at once, and never an upload of a renderer bound later
}
std::int32_t texture_upload_done(std::uint64_t upload) {
    const renderer::Renderer* r = staged();
    if (r == nullptr || upload >> kUploadSerialBits != store().upload_binding) return 1;
    if (!r->texture_uploads_done(upload & kUploadSerialMask)) return 0;
    return r->texture_upload_failed(upload & kUploadSerialMask) ? -1 : 1;
}
std::int32_t texture_load_image(std::uint64_t id, const void* encoded, std::uint64_t size) {
    settle_draws(id);
    RuntimeTexture* t = texture(id);
    if (t == nullptr || encoded == nullptr) return 0;
    std::string error;
    if (!t->load_image(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(encoded), static_cast<std::size_t>(size)), error)) {
        core::emit(core::Severity::Error, "script-render", "load image: " + error);
        return 0;
    }
    return 1;
}
// The encoders below take the services' lock only to copy the texels and the cache: the encode itself runs unlocked.
bool texture_snapshot(std::uint64_t id, assets::Image& rgba8) {
    const std::lock_guard lock(services_mutex());
    const RuntimeTexture* t = texture(id);
    if (t == nullptr) return false;
    rgba8 = t->rgba8();
    return true;
}
std::vector<std::uint8_t> texture_png(std::uint64_t id) {
    assets::Image rgba8;
    std::uint64_t version = 0;
    {
        const std::lock_guard lock(services_mutex());
        const RuntimeTexture* t = texture(id);
        if (t == nullptr) return {};
        const Store& s = store();
        if (s.png_id == id && s.png_version == t->version() && !s.png.empty()) return s.png;  // the size call and the copy call encode once
        rgba8 = t->rgba8();
        version = t->version();
    }
    std::vector<std::uint8_t> png = assets::encode_png(rgba8);
    const std::lock_guard lock(services_mutex());
    Store& s = store();
    s.png = png;
    s.png_id = id;
    s.png_version = version;
    return png;
}
std::uint64_t texture_encode_png(std::uint64_t id, void* out, std::uint64_t cap) {
    const std::vector<std::uint8_t> png = texture_png(id);
    if (out != nullptr && cap != 0 && !png.empty()) std::memcpy(out, png.data(), png.size() < cap ? png.size() : static_cast<std::size_t>(cap));
    return png.size();
}
std::int32_t texture_read_render(std::uint64_t rt, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::uint64_t tex, std::uint32_t dx, std::uint32_t dy) {
    if (renderer::Renderer* r = bound()) return r->read_pixels(rt, x, y, w, h, tex, dx, dy) ? 1 : 0;
    const auto sit = store().textures.find(rt);
    RuntimeTexture* dst = texture(tex);
    if (sit != store().textures.end() && sit->second.render && sit->second.render_has_pixels && dst != nullptr) {
        const RuntimeTexture& src = sit->second.texture;
        if (x > src.width() || y > src.height() || w > src.width() - x || h > src.height() - y) return 0;
        const bool encode = dst->format() == renderer::TextureFormat::RGBA8 && !dst->linear();
        for (std::uint32_t yy = 0; yy < h && dy < dst->height() && yy < dst->height() - dy; ++yy) {
            for (std::uint32_t xx = 0; xx < w && dx < dst->width() && xx < dst->width() - dx; ++xx) {
                const schema::Color p = src.get_pixel(x + xx, y + yy);
                const schema::Color c = encode ? schema::Color{renderer::linear_to_srgb(p.r), renderer::linear_to_srgb(p.g), renderer::linear_to_srgb(p.b), p.a} : p;
                dst->set_pixel(dx + xx, dy + yy, c);
            }
        }
        return 1;
    }
    need_renderer("ReadPixels from a render texture");
    return 0;
}

std::int32_t texture_blit(std::uint64_t source, std::uint64_t dest) {
    if (renderer::Renderer* r = bound()) return r->blit(source, dest) ? 1 : 0;
    const auto dit = store().textures.find(dest);
    if (dit == store().textures.end() || !dit->second.render) return 0;
    if (source == dest) return 1;
    const auto sit = store().textures.find(source);
    if (sit == store().textures.end()) return 0;
    if (sit->second.render && !sit->second.render_has_pixels) return 0;
    const RuntimeTexture& src = sit->second.texture;
    if (src.width() == 0 || src.height() == 0 || dit->second.width == 0 || dit->second.height == 0) return 0;
    const std::uint32_t sw = src.width(), sh = src.height(), dw = dit->second.width, dh = dit->second.height;
    const bool decode = !sit->second.render && src.format() == renderer::TextureFormat::RGBA8 && !src.linear();
    auto sample = [&](std::uint32_t x, std::uint32_t y) {
        const schema::Color c = src.get_pixel(std::min(x, sw - 1), std::min(y, sh - 1));
        const schema::Color l = decode ? schema::Color{assets::srgb_to_linear(c.r), assets::srgb_to_linear(c.g), assets::srgb_to_linear(c.b), c.a} : c;
        return sit->second.render ? l : schema::Color{l.r * l.a, l.g * l.a, l.b * l.a, l.a};  // a render texture holds premultiplied alpha
    };
    RuntimeTexture out(dw, dh, dit->second.render_format, true);
    for (std::uint32_t dy = 0; dy < dh; ++dy) {
        const float fy = (static_cast<float>(dy) + 0.5f) * static_cast<float>(sh) / static_cast<float>(dh) - 0.5f;
        const float cy = std::clamp(fy, 0.0f, static_cast<float>(sh - 1));
        const auto y0 = static_cast<std::uint32_t>(cy);
        const std::uint32_t y1 = std::min(y0 + 1, sh - 1);
        const float ty = cy - static_cast<float>(y0);
        for (std::uint32_t dx = 0; dx < dw; ++dx) {
            const float fx = (static_cast<float>(dx) + 0.5f) * static_cast<float>(sw) / static_cast<float>(dw) - 0.5f;
            const float cx = std::clamp(fx, 0.0f, static_cast<float>(sw - 1));
            const auto x0 = static_cast<std::uint32_t>(cx);
            const std::uint32_t x1 = std::min(x0 + 1, sw - 1);
            const float tx = cx - static_cast<float>(x0);
            const schema::Color c00 = sample(x0, y0), c10 = sample(x1, y0), c01 = sample(x0, y1), c11 = sample(x1, y1);
            auto mix = [&](float a, float b, float c, float d) { return (a * (1.0f - tx) + b * tx) * (1.0f - ty) + (c * (1.0f - tx) + d * tx) * ty; };
            out.set_pixel(dx, dy, schema::Color{mix(c00.r, c10.r, c01.r, c11.r), mix(c00.g, c10.g, c01.g, c11.g), mix(c00.b, c10.b, c01.b, c11.b), mix(c00.a, c10.a, c01.a, c11.a)});
        }
    }
    dit->second.texture = std::move(out);
    dit->second.render_has_pixels = true;
    return 1;
}

static_assert(sizeof(JageTextureDrawOp) == 104, "JageTextureDrawOp ABI layout");

renderer::TextureDrawOp decode_draw_op(const JageTextureDrawOp& in) noexcept {
    renderer::TextureDrawOp op;
    op.kind = static_cast<renderer::TextureDrawKind>(in.kind);
    op.blend = static_cast<renderer::TextureBlendMode>(in.blend);
    op.mask_channel = static_cast<renderer::TextureMaskChannel>(in.mask_channel);
    op.has_clip = in.has_clip != 0;
    op.source_texture = in.source_texture;
    op.mask_texture = in.mask_texture;
    op.color = {in.r, in.g, in.b, in.a};
    op.start = {in.x0, in.y0};
    op.end = {in.x1, in.y1};
    if (op.kind == renderer::TextureDrawKind::Stamp) {
        op.uv_rect = {in.p0, in.p1, in.p2, in.p3};
    } else {
        op.radius_start = in.p0;
        op.radius_end = in.p1;
        op.pressure_start = in.p2;
        op.pressure_end = in.p3;
    }
    op.hardness = in.hardness;
    op.rotation_radians = in.rotation;
    op.clip = {in.clip_x, in.clip_y, in.clip_w, in.clip_h};
    return op;
}

schema::Color cpu_sample_bilinear(const RuntimeTexture& src, bool is_render, float u, float v) noexcept {
    const std::uint32_t sw = src.width(), sh = src.height();
    if (sw == 0 || sh == 0) return {0, 0, 0, 0};
    const bool decode_srgb = !is_render && src.format() == renderer::TextureFormat::RGBA8 && !src.linear();
    auto fetch = [&](std::uint32_t x, std::uint32_t y) {
        const schema::Color c = src.get_pixel(std::min(x, sw - 1), std::min(y, sh - 1));
        if (decode_srgb) return schema::Color{assets::srgb_to_linear(c.r), assets::srgb_to_linear(c.g), assets::srgb_to_linear(c.b), c.a};
        return c;
    };
    const float fx = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(sw) - 0.5f;
    const float fy = std::clamp(v, 0.0f, 1.0f) * static_cast<float>(sh) - 0.5f;
    const float cx = std::clamp(fx, 0.0f, static_cast<float>(sw - 1));
    const float cy = std::clamp(fy, 0.0f, static_cast<float>(sh - 1));
    const auto x0 = static_cast<std::uint32_t>(cx), y0 = static_cast<std::uint32_t>(cy);
    const std::uint32_t x1 = std::min(x0 + 1, sw - 1), y1 = std::min(y0 + 1, sh - 1);
    const float tx = cx - static_cast<float>(x0), ty = cy - static_cast<float>(y0);
    const schema::Color c00 = fetch(x0, y0), c10 = fetch(x1, y0), c01 = fetch(x0, y1), c11 = fetch(x1, y1);
    auto mix = [&](float a, float b, float c, float d) { return (a * (1.0f - tx) + b * tx) * (1.0f - ty) + (c * (1.0f - tx) + d * tx) * ty; };
    return {mix(c00.r, c10.r, c01.r, c11.r), mix(c00.g, c10.g, c01.g, c11.g), mix(c00.b, c10.b, c01.b, c11.b), mix(c00.a, c10.a, c01.a, c11.a)};
}

std::int32_t texture_draw_cpu(std::uint64_t target, std::span<const renderer::TextureDrawOp> ops) {
    const auto dit = store().textures.find(target);
    if (dit == store().textures.end()) return 0;
    LocalTexture& dst_lt = dit->second;
    const std::uint32_t dw = dst_lt.render ? dst_lt.width : dst_lt.texture.width();
    const std::uint32_t dh = dst_lt.render ? dst_lt.height : dst_lt.texture.height();
    if (dw == 0 || dh == 0) return 0;
    if (ops.empty()) return 1;
    // Validate atomically before touching pixels.
    for (const renderer::TextureDrawOp& op : ops) {
        if (static_cast<std::uint8_t>(op.kind) > 2 || op.blend > renderer::TextureBlendMode::Min || static_cast<std::uint8_t>(op.mask_channel) > 4) return 0;
        if (!std::isfinite(op.color.r) || !std::isfinite(op.color.g) || !std::isfinite(op.color.b) || !std::isfinite(op.color.a)
            || !std::isfinite(op.start.x) || !std::isfinite(op.start.y) || !std::isfinite(op.end.x) || !std::isfinite(op.end.y)
            || !std::isfinite(op.uv_rect.x) || !std::isfinite(op.uv_rect.y) || !std::isfinite(op.uv_rect.z) || !std::isfinite(op.uv_rect.w)
            || !std::isfinite(op.radius_start) || !std::isfinite(op.radius_end) || !std::isfinite(op.pressure_start) || !std::isfinite(op.pressure_end)
            || !std::isfinite(op.hardness) || !std::isfinite(op.rotation_radians)) return 0;
        if (op.kind == renderer::TextureDrawKind::Brush && (op.radius_start < 0.0f || op.radius_end < 0.0f || op.pressure_start < 0.0f || op.pressure_end < 0.0f)) return 0;
        if (op.kind == renderer::TextureDrawKind::Stamp && (op.source_texture == 0 || op.end.x <= 0.0f || op.end.y <= 0.0f)) return 0;
        if (op.source_texture == target || op.mask_texture == target) return 0;
        if (op.source_texture != 0 && !store().textures.contains(op.source_texture)) return 0;
        if (op.mask_texture != 0 && !store().textures.contains(op.mask_texture)) return 0;
    }
    if (dst_lt.render && (!dst_lt.render_has_pixels || dst_lt.texture.width() != dw || dst_lt.texture.height() != dh)) {
        dst_lt.texture = RuntimeTexture(dw, dh, dst_lt.render_format, true);
        dst_lt.render_has_pixels = true;
    }
    const bool narrow = renderer::texture_layout(dst_lt.texture.format()).channels < 4;
    const bool dst_srgb = !dst_lt.render && dst_lt.texture.format() == renderer::TextureFormat::RGBA8 && !dst_lt.texture.linear();
    const std::size_t n = static_cast<std::size_t>(dw) * dh;
    std::vector<schema::Color> pm(n);
    for (std::uint32_t y = 0; y < dh; ++y) {
        for (std::uint32_t x = 0; x < dw; ++x) {
            const schema::Color c = dst_lt.texture.get_pixel(x, y);
            if (dst_lt.render) { pm[static_cast<std::size_t>(y) * dw + x] = c; continue; }
            const float lr = dst_srgb ? assets::srgb_to_linear(c.r) : c.r;
            const float lg = dst_srgb ? assets::srgb_to_linear(c.g) : c.g;
            const float lb = dst_srgb ? assets::srgb_to_linear(c.b) : c.b;
            pm[static_cast<std::size_t>(y) * dw + x] = {lr * c.a, lg * c.a, lb * c.a, c.a};
        }
    }
    auto smoothstep = [](float e0, float e1, float x) {
        if (e1 <= e0) return x >= e1 ? 1.0f : 0.0f;
        const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };
    for (const renderer::TextureDrawOp& op : ops) {
        if (op.kind == renderer::TextureDrawKind::Brush) {
            if (op.radius_start <= 0.0f && op.radius_end <= 0.0f) continue;
            if (op.blend != renderer::TextureBlendMode::Replace && op.pressure_start <= 0.0f && op.pressure_end <= 0.0f) continue;
        }
        std::int64_t x0 = 0, y0 = 0, x1 = dw, y1 = dh;
        if (op.has_clip) {
            x0 = std::max<std::int64_t>(0, op.clip.x);
            y0 = std::max<std::int64_t>(0, op.clip.y);
            x1 = std::min<std::int64_t>(dw, static_cast<std::int64_t>(op.clip.x) + static_cast<std::int64_t>(op.clip.width));
            y1 = std::min<std::int64_t>(dh, static_cast<std::int64_t>(op.clip.y) + static_cast<std::int64_t>(op.clip.height));
        }
        if (x1 <= x0 || y1 <= y0) continue;
        const auto src_it = op.source_texture != 0 ? store().textures.find(op.source_texture) : store().textures.end();
        const auto msk_it = op.mask_texture != 0 ? store().textures.find(op.mask_texture) : store().textures.end();
        const LocalTexture* src_lt = src_it != store().textures.end() ? &src_it->second : nullptr;
        const LocalTexture* msk_lt = msk_it != store().textures.end() ? &msk_it->second : nullptr;
        const bool is_replace = op.blend == renderer::TextureBlendMode::Replace;
        const bool is_erase = op.blend == renderer::TextureBlendMode::Erase;
        const bool is_min = op.blend == renderer::TextureBlendMode::Min;
        const float cos_r = core::detmath::cosf(op.rotation_radians);
        const float sin_r = core::detmath::sinf(op.rotation_radians);
        for (std::int64_t yy = y0; yy < y1; ++yy) {
            for (std::int64_t xx = x0; xx < x1; ++xx) {
                const float px = static_cast<float>(xx) + 0.5f, py = static_cast<float>(yy) + 0.5f;
                const float u = px / static_cast<float>(dw), v = py / static_cast<float>(dh);
                float mask = 1.0f;
                if (msk_lt != nullptr) {
                    const schema::Color m = (msk_lt->render && !msk_lt->render_has_pixels) ? schema::Color{0, 0, 0, 0} : cpu_sample_bilinear(msk_lt->texture, msk_lt->render, u, v);
                    switch (op.mask_channel) {
                        case renderer::TextureMaskChannel::Red: mask = std::clamp(m.r, 0.0f, 1.0f); break;
                        case renderer::TextureMaskChannel::Luma: mask = std::clamp(0.2126729f * m.r + 0.7151522f * m.g + 0.0721750f * m.b, 0.0f, 1.0f); break;
                        case renderer::TextureMaskChannel::InvertedAlpha: mask = std::clamp(1.0f - m.a, 0.0f, 1.0f); break;
                        case renderer::TextureMaskChannel::InvertedRed: mask = std::clamp(1.0f - m.r, 0.0f, 1.0f); break;
                        default: mask = std::clamp(m.a, 0.0f, 1.0f); break;
                    }
                }
                if (is_replace) { if (msk_lt != nullptr && mask <= 0.5f) continue; }
                else if (mask <= 0.0f) continue;
                schema::Color src{0, 0, 0, 0};
                if (op.kind == renderer::TextureDrawKind::Clear) {
                    const float a = std::clamp(op.color.a * (is_replace ? 1.0f : mask), 0.0f, 1.0f);
                    if (!is_replace && a <= 0.0f) continue;
                    src = is_erase ? schema::Color{0, 0, 0, a} : schema::Color{op.color.r * a, op.color.g * a, op.color.b * a, a};
                } else if (op.kind == renderer::TextureDrawKind::Brush) {
                    const float abx = op.end.x - op.start.x, aby = op.end.y - op.start.y;
                    const float l = std::sqrt(abx * abx + aby * aby);
                    const float r0 = std::max(op.radius_start, 0.0f), r1 = std::max(op.radius_end, 0.0f);
                    float sd = 0.0f, r_eff = 0.0f, t_eff = 0.0f, dvx = 0.0f, dvy = 0.0f;
                    if (l <= 1e-4f || std::fabs(r1 - r0) >= l) {
                        const bool pb = r1 > r0;
                        const float cx = pb ? op.end.x : op.start.x, cy = pb ? op.end.y : op.start.y;
                        r_eff = pb ? r1 : r0;
                        t_eff = pb ? 1.0f : 0.0f;
                        dvx = px - cx; dvy = py - cy;
                        sd = std::sqrt(dvx * dvx + dvy * dvy) - r_eff;
                    } else {
                        const float ux = abx / l, uy = aby / l;
                        const float vx = -uy, vy = ux;
                        const float pax = px - op.start.x, pay = py - op.start.y;
                        const float y = pax * ux + pay * uy;
                        const float x = std::fabs(pax * vx + pay * vy);
                        const float sin_a = (r0 - r1) / l;
                        const float cos_a = std::sqrt(std::max(1.0f - sin_a * sin_a, 0.0f));
                        const float k = -sin_a * x + cos_a * y;
                        if (k < 0.0f) {
                            sd = std::sqrt(pax * pax + pay * pay) - r0; t_eff = 0.0f; r_eff = r0; dvx = pax; dvy = pay;
                        } else if (k > cos_a * l) {
                            const float pbx = px - op.end.x, pby = py - op.end.y;
                            sd = std::sqrt(pbx * pbx + pby * pby) - r1; t_eff = 1.0f; r_eff = r1; dvx = pbx; dvy = pby;
                        } else {
                            sd = cos_a * x + sin_a * y - r0;
                            t_eff = std::clamp(y / l, 0.0f, 1.0f);
                            r_eff = r0 + (r1 - r0) * t_eff;
                            dvx = px - (op.start.x + abx * t_eff); dvy = py - (op.start.y + aby * t_eff);
                        }
                    }
                    if (r_eff <= 0.0f) continue;
                    const float pressure = std::clamp(op.pressure_start + (op.pressure_end - op.pressure_start) * t_eff, 0.0f, 1.0f);
                    float shape = 1.0f;
                    if (is_replace) { if (sd > 0.0f) continue; }
                    else {
                        const float inner = r_eff * std::clamp(op.hardness, 0.0f, 1.0f);
                        const float edge0 = std::min(inner, std::max(r_eff - 1.0f, 0.0f));
                        shape = 1.0f - smoothstep(edge0, r_eff, sd + r_eff);
                        if (shape <= 0.0f) continue;
                    }
                    if (src_lt != nullptr) {
                        const float rx = dvx * cos_r + dvy * sin_r, ry = -dvx * sin_r + dvy * cos_r;
                        const float tu = rx / (2.0f * std::max(r_eff, 1e-4f)) + 0.5f, tv = ry / (2.0f * std::max(r_eff, 1e-4f)) + 0.5f;
                        if (tu < 0.0f || tu > 1.0f || tv < 0.0f || tv > 1.0f) continue;
                        const schema::Color tip = (src_lt->render && !src_lt->render_has_pixels) ? schema::Color{0, 0, 0, 0} : cpu_sample_bilinear(src_lt->texture, src_lt->render, tu, tv);
                        if (is_replace) { if (tip.a <= 0.5f) continue; }
                        else shape *= std::clamp(tip.a, 0.0f, 1.0f);
                    }
                    const float a = std::clamp(op.color.a * pressure * (is_replace ? 1.0f : (shape * mask)), 0.0f, 1.0f);
                    if (!is_replace && a <= 0.0f) continue;
                    src = is_erase ? schema::Color{0, 0, 0, a} : schema::Color{op.color.r * a, op.color.g * a, op.color.b * a, a};
                } else {
                    const float rx = px - op.start.x, ry = py - op.start.y;
                    const float lx = rx * cos_r + ry * sin_r, ly = -rx * sin_r + ry * cos_r;
                    const float u01 = lx / op.end.x + 0.5f, v01 = ly / op.end.y + 0.5f;
                    if (u01 < 0.0f || u01 > 1.0f || v01 < 0.0f || v01 > 1.0f) continue;
                    const bool def_uv = op.uv_rect.z == 0.0f && op.uv_rect.w == 0.0f;
                    const float su = (def_uv ? 0.0f : op.uv_rect.x) + u01 * (def_uv ? 1.0f : op.uv_rect.z);
                    const float sv = (def_uv ? 0.0f : op.uv_rect.y) + v01 * (def_uv ? 1.0f : op.uv_rect.w);
                    const schema::Color texel = (src_lt->render && !src_lt->render_has_pixels) ? schema::Color{0, 0, 0, 0} : cpu_sample_bilinear(src_lt->texture, src_lt->render, su, sv);
                    const float pr = src_lt->render ? texel.r : texel.r * texel.a;
                    const float pg = src_lt->render ? texel.g : texel.g * texel.a;
                    const float pb = src_lt->render ? texel.b : texel.b * texel.a;
                    const float mw = is_replace ? 1.0f : mask;
                    const float ca = std::max(op.color.a, 0.0f);
                    const float out_a = std::clamp(texel.a * ca * mw, 0.0f, 1.0f);
                    const float out_r = pr * op.color.r * (ca * mw);
                    const float out_g = pg * op.color.g * (ca * mw);
                    const float out_b = pb * op.color.b * (ca * mw);
                    if (!is_replace && out_a <= 0.0f && (is_min || std::max({out_r, out_g, out_b}) <= 0.0f)) continue;
                    src = is_erase ? schema::Color{0, 0, 0, out_a} : schema::Color{out_r, out_g, out_b, out_a};
                }
                schema::Color& dst = pm[static_cast<std::size_t>(yy) * dw + static_cast<std::size_t>(xx)];
                switch (op.blend) {
                    case renderer::TextureBlendMode::Alpha: {
                        const float inv = 1.0f - src.a;
                        dst = {src.r + dst.r * inv, src.g + dst.g * inv, src.b + dst.b * inv, src.a + dst.a * inv};
                        break;
                    }
                    case renderer::TextureBlendMode::Additive:
                        dst = {src.r + dst.r, src.g + dst.g, src.b + dst.b, src.a + dst.a * (1.0f - src.a)};
                        break;
                    case renderer::TextureBlendMode::Erase: {
                        const float inv = 1.0f - src.a;
                        dst = {dst.r * inv, dst.g * inv, dst.b * inv, dst.a * inv};
                        break;
                    }
                    case renderer::TextureBlendMode::Max:
                        dst = {std::max(src.r, dst.r), std::max(src.g, dst.g), std::max(src.b, dst.b), std::max(src.a, dst.a)};
                        break;
                    case renderer::TextureBlendMode::Multiply: {
                        const float inv = 1.0f - src.a;
                        dst = {src.r * dst.r + dst.r * inv, src.g * dst.g + dst.g * inv, src.b * dst.b + dst.b * inv, dst.a};
                        break;
                    }
                    case renderer::TextureBlendMode::Replace:
                        dst = src;
                        break;
                    case renderer::TextureBlendMode::Min: {
                        // the colour laid on white, or the colour itself where it is above 1, as the shader's blend_source
                        const float inv = 1.0f - src.a;
                        dst.r = std::min(dst.r, std::max(src.r + inv, src.r / src.a));
                        dst.g = std::min(dst.g, std::max(src.g + inv, src.g / src.a));
                        dst.b = std::min(dst.b, std::max(src.b + inv, src.b / src.a));
                        break;
                    }
                }
            }
        }
    }
    std::vector<schema::Color> out_px(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (dst_lt.render || narrow) { out_px[i] = pm[i]; continue; }
        const float a = pm[i].a;
        const float sr = a > 1e-6f ? pm[i].r / a : 0.0f;
        const float sg = a > 1e-6f ? pm[i].g / a : 0.0f;
        const float sb = a > 1e-6f ? pm[i].b / a : 0.0f;
        if (dst_srgb) out_px[i] = {renderer::linear_to_srgb(std::clamp(sr, 0.0f, 1.0f)), renderer::linear_to_srgb(std::clamp(sg, 0.0f, 1.0f)), renderer::linear_to_srgb(std::clamp(sb, 0.0f, 1.0f)), std::clamp(a, 0.0f, 1.0f)};
        else out_px[i] = {sr, sg, sb, a};
    }
    return dst_lt.texture.set_pixels(out_px) ? 1 : 0;
}

std::int32_t texture_draw(std::uint64_t target, const JageTextureDrawOp* ops, std::uint32_t count) {
    if (target == 0 || (count > 0 && ops == nullptr)) return 0;
    std::vector<renderer::TextureDrawOp> decoded;
    decoded.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) decoded.push_back(decode_draw_op(ops[i]));
    // beside a render thread the ops wait for the next gate, unless a texture asset they read still has to be bound
    if (renderer::Renderer* r = staged(); r != nullptr && host().gate != nullptr) {
        auto resolved = [&](std::uint64_t tex_id) {
            return tex_id == 0 || core::is_script_local_id(tex_id) || r->runtime_texture(tex_id) != nullptr || r->render_texture_size(tex_id)[0] != 0 || r->texture_index(tex_id) != 0;
        };
        const bool stageable = std::all_of(decoded.begin(), decoded.end(), [&](const renderer::TextureDrawOp& op) { return resolved(op.source_texture) && resolved(op.mask_texture); });
        if (stageable) return r->stage_texture_draw(target, decoded) ? 1 : 0;
    }
    if (renderer::Renderer* r = bound()) {
        auto ensure_alias = [&](std::uint64_t tex_id) -> bool {
            if (tex_id == 0 || core::is_script_local_id(tex_id)) return true;
            if (r->runtime_texture(tex_id) != nullptr || r->render_texture_size(tex_id)[0] != 0 || r->texture_index(tex_id) != 0) return true;
            bool refused = false;
            const std::string key = texture_key(*r, tex_id, "TextureDraw", &refused);
            if (refused) return false;
            if (!key.empty() && r->textures().find(key) != 0) (void)r->textures().add_alias(renderer::Renderer::texture_reference(tex_id), key);
            return true;
        };
        for (const renderer::TextureDrawOp& op : decoded) {
            if (!ensure_alias(op.source_texture) || !ensure_alias(op.mask_texture)) return 0;
        }
        return r->draw_texture(target, decoded) ? 1 : 0;
    }
    return texture_draw_cpu(target, decoded);
}

// an asset texture a material draw reads gets the runtime reference the renderer looks it up by
bool alias_asset_texture(renderer::Renderer& r, std::uint64_t id, std::string_view member) {
    if (id == 0 || core::is_script_local_id(id)) return true;
    if (r.runtime_texture(id) != nullptr || r.render_texture_size(id)[0] != 0 || r.texture_index(id) != 0) return true;
    bool refused = false;
    const std::string key = texture_key(r, id, member, &refused);
    if (refused) return false;
    if (!key.empty() && r.textures().find(key) != 0) (void)r.textures().add_alias(renderer::Renderer::texture_reference(id), key);
    return true;
}

std::int32_t texture_blit_material(std::uint64_t source, std::uint64_t dest, std::uint64_t material, std::int32_t pass) {
    renderer::Renderer* r = bound();
    if (r == nullptr) { need_renderer("Images.Blit with a material"); return -1; }
    if (!alias_asset_texture(*r, source, "Images.Blit")) return 0;
    bind_draw_material(*r, material, "Images.Blit", true);
    return r->blit(source, dest, material, pass) ? 1 : 0;
}

std::int32_t texture_draw_mesh(std::uint64_t dest, std::uint64_t mesh, std::uint32_t submesh, std::uint64_t material, const float* matrix, const float* view_projection, const float* clear_color) {
    renderer::Renderer* r = bound();
    if (r == nullptr) { need_renderer("Images.DrawMesh"); return -1; }
    bind_draw_material(*r, material, "Images.DrawMesh", true);
    renderer::MeshIntoParams p;
    p.mesh = mesh;
    p.submesh = submesh;
    p.material = material;
    if (matrix != nullptr) std::memcpy(p.world.m, matrix, 64);
    if (view_projection != nullptr) std::memcpy(p.view_projection.m, view_projection, 64);
    if (clear_color != nullptr) { p.clear = true; p.clear_color = {clear_color[0], clear_color[1], clear_color[2], clear_color[3]}; }
    return r->draw_mesh_into(dest, p) ? 1 : 0;
}

std::int32_t texture_readback(std::uint64_t target) {
    if (target == 0) return 0;
    if (renderer::Renderer* r = bound()) return r->read_drawn_texture(target) ? 1 : 0;
    const auto it = store().textures.find(target);
    return (it != store().textures.end() && !it->second.render) ? 1 : 0;
}

constexpr std::uint64_t kLocalReadbackBit = 1ULL << 63;

std::uint64_t texture_readback_request(std::uint64_t target, std::int32_t x, std::int32_t y, std::int32_t width, std::int32_t height) {
    if (target == 0) {
        core::emit(core::Severity::Error, "script-render", "TextureDraw.RequestReadBack: invalid runtime texture");
        return 0;
    }
    if (x < 0 || y < 0 || width < 0 || height < 0) {
        core::emit(core::Severity::Error, "script-render", "TextureDraw.RequestReadBack: rect has negative origin or size");
        return 0;
    }
    const auto ux = static_cast<std::uint32_t>(x), uy = static_cast<std::uint32_t>(y);
    const auto uw = static_cast<std::uint32_t>(width), uh = static_cast<std::uint32_t>(height);
    if (renderer::Renderer* r = staged(); r != nullptr) {
        if (host().gate != nullptr) return r->stage_texture_readback(target, ux, uy, uw, uh);
        return r->request_texture_readback(target, ux, uy, uw, uh);
    }
    Store& s = store();
    if (s.local_readbacks.size() >= renderer::Renderer::kMaxPendingTextureReadbacks) {
        core::emit(core::Severity::Warning, "script-render", "TextureDraw.RequestReadBack: pending queue full (" + std::to_string(renderer::Renderer::kMaxPendingTextureReadbacks) + " max)");
        return 0;
    }
    const auto it = s.textures.find(target);
    if (it == s.textures.end() || it->second.render) {
        core::emit(core::Severity::Error, "script-render", "TextureDraw.RequestReadBack: unknown runtime texture");
        return 0;
    }
    const RuntimeTexture& tex = it->second.texture;
    const std::uint32_t tw = tex.width(), th = tex.height();
    if (tw == 0 || th == 0) {
        core::emit(core::Severity::Error, "script-render", "TextureDraw.RequestReadBack: runtime texture has zero extent");
        return 0;
    }
    std::uint32_t rx = ux, ry = uy, rw = uw, rh = uh;
    if (rw == 0 && rh == 0) {
        if (rx != 0 || ry != 0) {
            core::emit(core::Severity::Error, "script-render", "TextureDraw.RequestReadBack: empty rect with non-zero origin");
            return 0;
        }
        rw = tw; rh = th;
    } else if (rw == 0 || rh == 0 || rx > tw || ry > th || rw > tw - rx || rh > th - ry) {
        core::emit(core::Severity::Error, "script-render", "TextureDraw.RequestReadBack: rect leaves the runtime texture");
        return 0;
    }
    Store::LocalTextureReadback entry;
    entry.width = rw;
    entry.height = rh;
    entry.rgba8 = tex.rgba8_rect(rx, ry, rw, rh);
    const std::uint64_t id = kLocalReadbackBit | (++s.next_local_readback_id);
    s.local_readbacks.emplace(id, std::move(entry));
    return id;
}

std::int32_t texture_readback_poll(std::uint64_t request, std::uint32_t* out_width, std::uint32_t* out_height, void** out_data, std::uint64_t* out_bytes) {
    if (out_width != nullptr) *out_width = 0;
    if (out_height != nullptr) *out_height = 0;
    if (out_data != nullptr) *out_data = nullptr;
    if (out_bytes != nullptr) *out_bytes = 0;
    if (request == 0) return -1;
    if ((request & kLocalReadbackBit) != 0) {
        Store& s = store();
        const auto it = s.local_readbacks.find(request);
        if (it == s.local_readbacks.end()) return -1;
        const std::uint32_t w = it->second.width, h = it->second.height;
        const std::vector<std::uint8_t> bytes = std::move(it->second.rgba8);
        s.local_readbacks.erase(it);
        if (bytes.empty()) return -1;
        if (out_width != nullptr) *out_width = w;
        if (out_height != nullptr) *out_height = h;
        const std::uint64_t n = owned_array<std::uint8_t>(bytes, out_data);
        if (out_bytes != nullptr) *out_bytes = n;
        return n > 0 ? 1 : -1;
    }
    renderer::Renderer* r = staged();
    if (r == nullptr) return -1;
    if (host().gate == nullptr) r->pump_texture_readbacks();
    std::uint32_t w = 0, h = 0;
    std::vector<std::uint8_t> bytes;
    const std::int32_t state = r->take_texture_readback(request, w, h, bytes);
    if (state <= 0) return state;
    if (bytes.empty()) return -1;
    if (out_width != nullptr) *out_width = w;
    if (out_height != nullptr) *out_height = h;
    const std::uint64_t n = owned_array<std::uint8_t>(bytes, out_data);
    if (out_bytes != nullptr) *out_bytes = n;
    return n > 0 ? 1 : -1;
}

std::uint64_t texture_encode_jpg_snapshot(std::uint64_t id, std::int32_t quality, void** data) {
    if (data != nullptr) *data = nullptr;
    assets::Image rgba8;
    if (!texture_snapshot(id, rgba8)) return 0;
    const std::vector<std::uint8_t> jpg = renderer::encode_jpeg(rgba8, quality);
    if (jpg.empty()) return 0;
    return owned_array<std::uint8_t>(jpg, data);
}

struct ScreenCaptureEntry {
    int state = 0;  // 0 pending/in_flight, 1 ready, -1 failed
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
    ScreenCaptureCallback callback;
};

struct ScreenCaptureChannel {
    std::mutex mutex;
    bool available = false;
    std::uint64_t next_id = 0;
    std::uint64_t next_batch = 0;
    std::vector<std::uint64_t> pending;
    std::map<std::uint64_t, std::vector<std::uint64_t>> in_flight_batches;
    std::map<std::uint64_t, ScreenCaptureEntry> entries;
};

ScreenCaptureChannel& screen_capture_channel() {
    static auto* c = new ScreenCaptureChannel();
    return *c;
}

std::uint64_t screen_capture_request() {
    ScreenCaptureChannel& ch = screen_capture_channel();
    const std::lock_guard lock(ch.mutex);
    if (!ch.available) {
        core::emit(core::Severity::Error, "script-render", "screen capture needs a host with a presented frame (not available on server or headless profiles)");
        return 0;
    }
    if (ch.pending.size() >= kMaxDeferredScreenCaptures) {
        core::emit(core::Severity::Warning, "script-render",
            "screen capture deferred queue full (" + std::to_string(kMaxDeferredScreenCaptures) + " pending): request refused");
        return 0;
    }
    const std::uint64_t id = ++ch.next_id;
    ch.entries.emplace(id, ScreenCaptureEntry{});
    ch.pending.push_back(id);
    return id;
}

std::int32_t screen_capture_poll_bytes_snapshot(std::uint64_t req, std::uint32_t* out_width, std::uint32_t* out_height, void** out_data, std::uint64_t* out_bytes) {
    if (out_width != nullptr) *out_width = 0;
    if (out_height != nullptr) *out_height = 0;
    if (out_data != nullptr) *out_data = nullptr;
    if (out_bytes != nullptr) *out_bytes = 0;
    if (req == 0) return -1;
    std::uint32_t w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
    {
        ScreenCaptureChannel& ch = screen_capture_channel();
        const std::lock_guard lock(ch.mutex);
        const auto it = ch.entries.find(req);
        if (it == ch.entries.end()) return -1;
        if (it->second.state == 0) return 0;
        if (it->second.state < 0) { ch.entries.erase(it); return -1; }
        w = it->second.width;
        h = it->second.height;
        rgba = std::move(it->second.rgba);
        ch.entries.erase(it);
    }
    const std::size_t expected = static_cast<std::size_t>(w) * h * 4;
    if (w == 0 || h == 0 || rgba.size() != expected) return -1;
    const std::uint64_t count = owned_array<std::uint8_t>(rgba, out_data);
    if (count != expected) return -1;
    if (out_width != nullptr) *out_width = w;
    if (out_height != nullptr) *out_height = h;
    if (out_bytes != nullptr) *out_bytes = count;
    return 1;
}

std::int32_t screen_capture_poll(std::uint64_t req, std::uint64_t* out_texture) {
    if (out_texture != nullptr) *out_texture = 0;
    if (req == 0) return -1;
    std::uint32_t w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
    {
        ScreenCaptureChannel& ch = screen_capture_channel();
        const std::lock_guard lock(ch.mutex);
        const auto it = ch.entries.find(req);
        if (it == ch.entries.end()) return -1;
        if (it->second.state == 0) return 0;
        if (it->second.state < 0) { ch.entries.erase(it); return -1; }
        w = it->second.width;
        h = it->second.height;
        rgba = std::move(it->second.rgba);
        ch.entries.erase(it);
    }
    const std::size_t n = static_cast<std::size_t>(w) * h;
    if (w == 0 || h == 0 || rgba.size() != n * 4) return -1;
    std::vector<renderer::Color32> px(n);
    std::memcpy(px.data(), rgba.data(), n * sizeof(renderer::Color32));
    const std::uint64_t id = local_id();
    store().object_names[id] = "screen-capture";
    if (renderer::Renderer* r = bound()) {
        if (r->create_texture("screen-capture", w, h, renderer::TextureFormat::RGBA8, false, false, id) == 0) { store().object_names.erase(id); return -1; }
        RuntimeTexture* t = r->runtime_texture(id);
        if (t == nullptr || !t->set_pixels32(px) || !r->apply_texture(id)) { (void)r->destroy_texture(id); store().object_names.erase(id); return -1; }
        store().renderer_textures.insert(id);
    } else {
        LocalTexture& lt = store().textures[id];
        lt.texture = RuntimeTexture(w, h, renderer::TextureFormat::RGBA8, false);
        lt.mip_chain = false;
        if (!lt.texture.set_pixels32(px)) { store().textures.erase(id); store().object_names.erase(id); return -1; }
    }
    if (out_texture != nullptr) *out_texture = id;
    return 1;
}

std::int32_t render_texture_resize(std::uint64_t id, std::uint32_t w, std::uint32_t h) {
    if (id == 0 || w == 0 || h == 0) return 0;
    if (renderer::Renderer* r = bound()) {
        if (r->render_texture_size(id)[0] == 0) return 0;
        if (!r->bind_render_texture(id, w, h)) return 0;
        if (const auto it = store().render_textures.find(id); it != store().render_textures.end()) it->second = {w, h};
        return 1;
    }
    const auto it = store().textures.find(id);
    if (it == store().textures.end() || !it->second.render) return 0;
    it->second.width = w;
    it->second.height = h;
    it->second.render_has_pixels = false;
    return 1;
}

std::int32_t render_texture_release(std::uint64_t id) {
    if (id == 0) return 0;
    if (renderer::Renderer* r = bound()) return r->release_render_texture(id) ? 1 : 0;
    const auto it = store().textures.find(id);
    if (it == store().textures.end() || !it->second.render) return 0;
    it->second.texture = RuntimeTexture{};
    it->second.render_has_pixels = false;
    return 1;
}

std::int32_t entity_visual_ready(JageWorld* world, std::uint64_t entity) {
    if (visual_ready_refused(world)) return 1;
    if (world == nullptr || entity == 0 || scenes_waiting_loads()) return 1;
    renderer::Renderer* r = staged();
    if (r == nullptr) return 1;
    const ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (!w.alive(e)) return 1;
    if (r->is_entity_held(w.id(), e.id())) return 0;
    const renderer::MeshRenderer* mr = w.get_read<renderer::MeshRenderer>(e);
    if (mr == nullptr) return 1;
    thread_local std::vector<std::uint64_t> materials;
    materials.clear();
    const std::size_t slots = std::max<std::size_t>(1, renderer::material_count(*mr));
    for (std::size_t s = 0; s < slots; ++s) materials.push_back(renderer::material_of(*mr, s));
    return r->assets_visual_ready(mr->mesh.id, materials) ? 1 : 0;
}

// Assets.Bind groups (manual 22, "Assets bound ahead"): the handle's ids, pinned until its release; a streamer group while assets bind
// off the frame, else bound at the call with the ids that did not bind counted. `waits`: the streamer that takes it comes later.
struct BindGroup {
    std::map<std::uint64_t, assets::detail::ImportWait> imports;
    std::vector<std::uint64_t> ids;
    bool streamed = false, waits = false;
    std::uint32_t failed = 0;
};
std::map<std::uint64_t, BindGroup>& bind_groups() {
    static auto* g = new std::map<std::uint64_t, BindGroup>();
    return *g;
}
std::uint64_t g_next_bind_group = 1;
struct WaitingPrefab { std::uint64_t group = 0; std::string name; scene::Document document; };
std::vector<WaitingPrefab>& waiting_prefabs() {
    static auto* w = new std::vector<WaitingPrefab>();
    return *w;
}

// an asset bound now for the scenes as a missed one is bound again; true when it is bound as a mesh, material or sprite (Assets.IsBound)
bool bind_asset_now(renderer::Renderer& r, std::uint64_t id, scene::Project& project) {
    const core::LoadWait held("an asset Assets.Bind binds at once");
    const assets::KeepModels keep(store().kept_models);
    std::string error;
    assets::Database* db = database(project.folder());
    // a sprite, an atlas or a Single texture binds with its page
    if (db != nullptr && renderer::sprite_page_of(*db, id) != 0) {
        if (!renderer::bind_sprite_asset(r, *db, id, error, {}, renderer::Renderer::AssetOwner::Scenes)) core::emit(core::Severity::Warning, "script-render", "Assets.Bind of sprite " + assets::AssetId{id}.str() + ": " + error);
        return r.asset_bound_now(id);
    }
    // a material as the census and the stream decide it: a JSON file material_json_kind reads as one, or a model's material
    bool material = false;
    if (db != nullptr) {
        assets::ModelMaterial mm;
        const auto rec = db->find(assets::AssetId{id});
        if (rec != nullptr) {
            std::string text;
            core::json::Value v;
            core::json::ParseError perr;
            material = rec->path.ends_with(".json") && platform::read_text(db->checked_file(rec->path), text) && core::json::parse(text, v, perr) &&
                       renderer::material_json_kind(v) != renderer::MaterialJsonKind::None;
        } else {
            material = assets::load_model_material(*db, assets::AssetId{id}, mm, error);
        }
    }
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    core::json::Object mr;
    mr.emplace_back(material ? "material" : "mesh", core::json::Value(std::string(hex)));
    scene::Document doc;
    scene::Entity& bind = doc.create("bind", scene::LocalId{});
    bind.components["MeshRenderer"] = core::json::Value(std::move(mr));
    if (!material && mesh_has_skin(db, id)) bind.components["SkinnedMesh"] = core::json::Value(core::json::Object{});
    constexpr auto owner = renderer::Renderer::AssetOwner::Scenes;
    const auto req = assets::AssetRequester::script("Assets.Bind");
    (void)(db != nullptr ? renderer::bind_project_assets(r, project, *db, doc, error, nullptr, owner, req) : renderer::bind_project_assets(r, project, doc, error, nullptr, owner, req));
    return r.asset_bound_now(id);
}

std::uint64_t assets_bind(const std::uint64_t* ids, std::uint32_t count) {
    renderer::Renderer* r = bound();
    const std::uint64_t handle = g_next_bind_group++;
    BindGroup g;
    std::unordered_set<std::uint64_t> seen;
    for (std::uint32_t i = 0; ids != nullptr && i < count; ++i)
        if (ids[i] != 0 && !core::is_script_local_id(ids[i]) && seen.insert(ids[i]).second) g.ids.push_back(ids[i]);
    if (r == nullptr) { bind_groups()[handle] = std::move(g); return handle; }
    gate();
    for (const std::uint64_t id : g.ids) r->pin_asset(id);
    if (host().prefab_streamer != nullptr && r->awaiting_assets()) {
        g.streamed = true;
        host().prefab_streamer->bind_ahead(handle, g.ids);
    } else if (r->awaiter_follows()) {
        g.streamed = g.waits = true;
    } else {
        std::shared_ptr<scene::Project> project;
        std::string error;
        for (const std::uint64_t id : g.ids) {
            assets::detail::ImportWait imports;
            if (waiting_for_model(id, imports)) {
                g.imports.emplace(id, std::move(imports));
                continue;
            }
            if (r->own_bound_for_scenes(id) && r->asset_bound_now(id)) continue;
            if (!project) project = run_project(error);
            if (host().renderer != r) return 0;
            if (!project || !bind_asset_now(*r, id, *project)) ++g.failed;
        }
    }
    bind_groups()[handle] = std::move(g);
    return handle;
}

std::uint32_t assets_bind_state(std::uint64_t group, std::uint32_t* failed) {
    if (failed != nullptr) *failed = 0;
    if (presentation_refused(nullptr, "AssetBind.Pending, Failed and IsDone")) return 0;
    const auto it = bind_groups().find(group);
    if (it == bind_groups().end()) return 0;
    if (const renderer::Renderer* r = staged(); it->second.waits && r != nullptr)
        return static_cast<std::uint32_t>(std::count_if(it->second.ids.begin(), it->second.ids.end(), [r](std::uint64_t id) { return !r->asset_bound_now(id); }));
    if (!it->second.streamed || host().prefab_streamer == nullptr) {
        if (failed != nullptr) *failed = it->second.failed;
        return static_cast<std::uint32_t>(it->second.imports.size());
    }
    const renderer::StreamedAssets::AheadState st = host().prefab_streamer->ahead_state(group);
    if (failed != nullptr) *failed = st.failed;
    return st.pending;
}

std::uint32_t load_ready(JageWorld* world, std::uint32_t kind, std::uint64_t id, double x, double z, std::uint32_t whole) {
    if (presentation_refused(world, "LoadDetail")) return 0;
    const auto detail = whole ? renderer::LoadDetail::Whole : renderer::LoadDetail::Coarse;
    auto* stream = host().prefab_streamer;
    if (kind == 0) {
        if (assets_bind_state(id, nullptr)) return 0;
        const auto it = bind_groups().find(id);
        return !stream || it == bind_groups().end() || stream->ready(it->second.ids, detail);
    }
    if (!world) return 0;
    if (kind == 1) return scene_detail_ready(world, static_cast<std::uint32_t>(id), whole != 0);
    return stream && stream->ready({world_of(world).id(), static_cast<std::uint32_t>(id), x, z, kind == 3}, detail);
}

void assets_bind_release(std::uint64_t group) {
    const auto it = bind_groups().find(group);
    if (it == bind_groups().end()) return;
    gate();
    if (renderer::Renderer* r = bound()) for (const std::uint64_t id : it->second.ids) r->unpin_asset(id);
    if (it->second.streamed && host().prefab_streamer != nullptr) host().prefab_streamer->drop_ahead(group);
    bind_groups().erase(it);
}

std::int32_t asset_bound(std::uint64_t id) {
    if (presentation_refused(nullptr, "Assets.IsBound")) return 1;
    const renderer::Renderer* r = staged();
    return r == nullptr || r->asset_bound_now(id) ? 1 : 0;
}

// ---- sprites and sorting layers (manual 46, "Scripts") ----

std::int32_t sprite_info(std::uint64_t sprite, JageSpriteInfo* out) {
    if (out == nullptr || sprite == 0) return 0;
    *out = JageSpriteInfo{};
    // a runtime sprite answers with its texture's size now, and 0 once the texture is gone or the rect no longer fits it
    if (const auto it = store().runtime_sprites.find(sprite); it != store().runtime_sprites.end()) {
        const renderer::Renderer* r = staged();
        const std::array<std::uint32_t, 2> size = r != nullptr ? r->runtime_sprite_texture_size(sprite) : std::array<std::uint32_t, 2>{0, 0};
        if (size[0] == 0) return 0;
        *out = it->second;
        out->texture_width = size[0];
        out->texture_height = size[1];
        return 1;
    }
    assets::Database* db = database(project_folder());
    assets::SpriteInfo info;
    if (db == nullptr || !assets::read_sprite(*db, assets::AssetId{sprite}, info)) return 0;
    out->texture = info.texture.value;
    out->x = info.def.rect.x; out->y = info.def.rect.y; out->width = info.def.rect.width; out->height = info.def.rect.height;
    out->pivot_x = info.def.pivot.x; out->pivot_y = info.def.pivot.y;
    out->pixels_per_unit = info.pixels_per_unit;
    out->border_left = info.def.border[0]; out->border_bottom = info.def.border[1]; out->border_right = info.def.border[2]; out->border_top = info.def.border[3];
    out->texture_width = info.texture_width; out->texture_height = info.texture_height;
    return 1;
}

std::uint64_t sprite_create(std::uint64_t texture, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, float pivot_x, float pivot_y, float pixels_per_unit, const std::uint32_t* border) {
    renderer::Renderer* r = bound();
    if (r == nullptr) { need_renderer("Sprite.Create"); return 0; }
    if (texture == 0) return 0;
    bool refused = false;
    const std::string key = texture_key(*r, texture, "Sprite.Create", &refused);
    if (refused) return 0;
    std::uint16_t b[4] = {0, 0, 0, 0};
    for (int i = 0; border != nullptr && i < 4; ++i) b[i] = static_cast<std::uint16_t>(std::min<std::uint32_t>(border[i], 0xFFFFu));
    if (std::uint32_t{b[0]} + b[2] > width || std::uint32_t{b[1]} + b[3] > height) return 0;
    const std::uint64_t id = r->create_sprite(key, assets::SpriteRect{x, y, width, height}, schema::Vec2{pivot_x, pivot_y}, pixels_per_unit, b);
    if (id == 0) return 0;
    const auto size = r->textures().size(key);
    JageSpriteInfo info{};
    info.texture = texture;
    info.x = x; info.y = y; info.width = width; info.height = height;
    info.pivot_x = pivot_x; info.pivot_y = pivot_y; info.pixels_per_unit = pixels_per_unit;
    info.border_left = b[0]; info.border_bottom = b[1]; info.border_right = b[2]; info.border_top = b[3];
    info.texture_width = size[0]; info.texture_height = size[1];
    info.runtime = 1;
    store().runtime_sprites[id] = info;
    return id;
}

void sprite_destroy(std::uint64_t sprite) {
    if (store().runtime_sprites.erase(sprite) == 0) return;
    if (renderer::Renderer* r = bound()) r->destroy_sprite(sprite);
}

std::uint32_t terrain_layer_mask(std::uint32_t index, float* rgba, float* depth) {
    const renderer::Renderer* r = staged();
    if (!r || !rgba || !depth) return 0;
    const auto layer = r->terrain_layer_mask(index);
    if (!layer.valid) return 0;
    std::copy(layer.mean.begin(), layer.mean.end(), rgba);
    *depth = layer.height_blend;
    return layer.has_mask ? 2u : 1u;
}

std::uint32_t terrain_layer_depth(std::uint32_t index, float* depth, float* level) {
    const renderer::Renderer* r = staged();
    if (!r || !depth || !level) return 0;
    const auto layer = r->terrain_layer_mask(index);
    *depth = layer.depth;
    *level = layer.level;
    return layer.valid ? 1u : 0u;
}

std::uint32_t terrain_relief(double x, double z, float* ground, float* height) {
    const renderer::Renderer* r = staged();
    return r && ground && height && r->terrain_relief(x, z, *ground, *height) ? 1u : 0u;
}

std::uint32_t material_programs(std::uint64_t id) {
    const renderer::Renderer* r = staged();
    return r != nullptr ? static_cast<std::uint32_t>(r->material_programs(id)) : 0u;
}

std::uint32_t programs_in_making() {
    const renderer::Renderer* r = staged();
    return r != nullptr ? static_cast<std::uint32_t>(std::min<std::uint64_t>(r->programs_in_making(), 0x7FFFFFFFu)) : 0u;
}

void render_refresh_lighting(const double* box) {
    renderer::Renderer* r = staged();
    if (r == nullptr) return;
    if (box == nullptr) { r->refresh_lighting(); return; }
    std::array<double, 6> told{};
    std::copy(box, box + told.size(), told.begin());
    r->refresh_lighting(told);
}

std::uint32_t terrain_contact(double x, double z, std::uint8_t* layers, float* weights) {
    // The source and tile locks protect CPU paint during streaming without flushing staged draws.
    const renderer::Renderer* r = staged();
    if (!r || !layers || !weights) return 0;
    const auto contact = r->terrain_contact(x, z);
    std::copy_n(contact.layers.begin(), contact.count, layers);
    std::copy_n(contact.weights.begin(), contact.count, weights);
    return contact.count;
}

// ---- vegetation cells (manual 48, "C#") ----

#if JAGE_SCRIPT_VEGETATION
renderer::Renderer* drawn_cells(const char* what) {
    renderer::Renderer* r = bound();
    if (r == nullptr) { need_renderer(what); return nullptr; }
    if (vegetation::has_drawn_cells(*r)) return r;
    core::emit(core::Severity::Warning, "script-render", std::string(what) + ": no vegetation cells draw in this run (the world names no vegetation table)");
    return nullptr;
}

std::int32_t vegetation_set_cells(std::int32_t chunk_x, std::int32_t chunk_z, std::uint32_t x, std::uint32_t z, std::uint32_t width, std::uint32_t height, const std::uint32_t* cells) {
    if (cells == nullptr || width == 0 || height == 0) return 0;
    renderer::Renderer* r = drawn_cells("Vegetation.SetCells");
    if (r == nullptr) return 0;
    std::string error;
    const std::span<const std::uint32_t> words(cells, static_cast<std::size_t>(width) * height);
    if (vegetation::set_drawn_cells(*r, chunk_x, chunk_z, vegetation::CellRect{x, z, width, height}, words, error)) return 1;
    core::emit(core::Severity::Warning, "script-render", "Vegetation.SetCells: " + error);
    return 0;
}

std::int32_t vegetation_get_cells(std::int32_t chunk_x, std::int32_t chunk_z, std::uint32_t x, std::uint32_t z, std::uint32_t width, std::uint32_t height, std::uint32_t* out) {
    if (out == nullptr || width == 0 || height == 0) return 0;
    renderer::Renderer* r = drawn_cells("Vegetation.GetCells");
    if (r == nullptr) return 0;
    std::string error;
    std::vector<std::uint32_t> words;
    if (!vegetation::get_drawn_cells(*r, chunk_x, chunk_z, vegetation::CellRect{x, z, width, height}, words, error) || words.size() != static_cast<std::size_t>(width) * height) {
        core::emit(core::Severity::Warning, "script-render", "Vegetation.GetCells: " + error);
        return 0;
    }
    std::memcpy(out, words.data(), words.size() * sizeof(std::uint32_t));
    return 1;
}

std::uint32_t vegetation_stats(std::uint64_t* out, std::uint32_t capacity) {
    renderer::Renderer* r = staged();
    std::uint64_t values[vegetation::kDrawnStats] = {};
    if (r == nullptr || !vegetation::drawn_stats(*r, values)) return 0;
    static_assert(vegetation::kDrawnStats == JAGE_VEGETATION_STATS, "the C# statistics row mirrors drawn_stats");
    for (std::uint32_t i = 0; out != nullptr && i < capacity && i < JAGE_VEGETATION_STATS; ++i) out[i] = values[i];
    return JAGE_VEGETATION_STATS;
}

std::uint32_t vegetation_plant_levels(std::uint32_t plant, double* out, std::uint32_t capacity) {
    renderer::Renderer* r = staged();
    std::vector<double> values;
    if (r == nullptr || !vegetation::drawn_levels(*r, plant, values)) return 0;
    for (std::uint32_t i = 0; out != nullptr && i < capacity && i < values.size(); ++i) out[i] = values[i];
    return static_cast<std::uint32_t>(values.size() / vegetation::kDrawnLevelValues);
}
#else
std::int32_t vegetation_set_cells(std::int32_t, std::int32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint32_t*) { return 0; }
std::int32_t vegetation_get_cells(std::int32_t, std::int32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t*) { return 0; }
std::uint32_t vegetation_stats(std::uint64_t*, std::uint32_t) { return 0; }
std::uint32_t vegetation_plant_levels(std::uint32_t, double*, std::uint32_t) { return 0; }
#endif

}  // namespace

bool ui_sprite(std::string_view spec, JageSpriteInfo& info, std::string& texture_source) {
    std::uint64_t id = 0;
    if (const assets::AssetId parsed = spec.size() == 16 ? assets::AssetId::parse(spec) : assets::AssetId{}; parsed.valid()) id = parsed.value;
    assets::Database* db = id != 0 && store().runtime_sprites.contains(id) ? nullptr : database(project_folder());
    if (id == 0 && db != nullptr) id = assets::find_sprite(*db, spec).value;
    if (id == 0 || sprite_info(id, &info) == 0) return false;
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(info.texture));
    if (info.runtime != 0) { texture_source.assign("jage-texture:").append(hex); return true; }
    const auto texture = db != nullptr ? db->find(assets::AssetId{info.texture}) : nullptr;
    if (texture == nullptr) return false;
    texture_source = "asset:" + texture->path;
    return true;
}

namespace {

// the renderer's table where one is bound (the player and the editor give it the project's), else the project's own
renderer::SpriteSettings sorting_settings() {
    if (const renderer::Renderer* r = staged()) return r->sprite_settings();
    struct Read { std::weak_ptr<scene::Project> project; renderer::SpriteSettings settings; };
    static Read last;
    std::string error;
    const auto project = run_project(error);
    if (!project) return {};
    if (last.project.lock() != project) last = Read{project, renderer::project_sprite_settings(project->settings())};
    return last.settings;
}

std::uint32_t sorting_layer_count() { return static_cast<std::uint32_t>(sorting_settings().sorting_layers.size()); }

std::uint32_t sorting_layer_at(std::uint32_t rank, std::uint32_t* id, char* name, std::uint32_t capacity) {
    const renderer::SpriteSettings settings = sorting_settings();
    if (rank >= settings.sorting_layers.size()) return 0;
    const renderer::SortingLayer& layer = settings.sorting_layers[rank];
    if (id != nullptr) *id = layer.id;
    if (name != nullptr && capacity >= layer.name.size()) std::memcpy(name, layer.name.data(), layer.name.size());
    return static_cast<std::uint32_t>(layer.name.size());
}

std::int32_t sorting_layer_rank(std::uint32_t id) {
    bool known = false;
    const std::uint32_t rank = sorting_settings().rank_of(id, &known);
    return known ? static_cast<std::int32_t>(rank) : -1;
}

std::uint64_t sprites_preload(const std::uint64_t* ids, std::uint32_t count) {
    Store& s = store();
    const std::uint64_t handle = ++s.next_sprite_preload;
    Store::SpritePreload& preload = s.sprite_preloads[handle];
    for (std::uint32_t i = 0; ids != nullptr && i < count; ++i)
        if (ids[i] != 0 && std::find(preload.ids.begin(), preload.ids.end(), ids[i]) == preload.ids.end()) preload.ids.push_back(ids[i]);
    if (renderer::Renderer* r = bound()) { r->preload_sprites(preload.ids); preload.pinned = true; }
    return handle;
}

std::uint32_t sprites_preload_state(std::uint64_t handle) {
    if (presentation_refused(nullptr, "SpritePreload.Pending and IsDone")) return 0;
    const auto it = store().sprite_preloads.find(handle);
    const renderer::Renderer* r = staged();
    if (it == store().sprite_preloads.end() || r == nullptr) return 0;
    std::uint32_t pending = 0;
    for (const std::uint64_t id : it->second.ids) if (!r->asset_bound_now(id)) ++pending;
    return pending;
}

// only the pins this handle took come off: a handle made without a renderer pinned nothing
void sprites_preload_release(std::uint64_t handle) {
    const auto it = store().sprite_preloads.find(handle);
    if (it == store().sprite_preloads.end()) return;
    if (renderer::Renderer* r = it->second.pinned ? bound() : nullptr) r->release_preloaded_sprites(it->second.ids);
    store().sprite_preloads.erase(it);
}

std::int32_t material_get_queue(std::uint64_t id) {
    if (const auto read = read_material(id, "Material.FromAsset"); read.value != nullptr) return read.value->render_queue();
    if (renderer::Renderer* r = bound()) {
        if (const renderer::MaterialAsset* a = r->material_asset_or_hurry(id)) return a->render_queue();
        if (const RuntimeMaterial* g = r->graph_material_asset_or_hurry(id)) return g->render_queue();
    }
    return 2000;
}

void destroy_native_property_block(std::uint64_t id) {
    if (id == 0) return;
    Store& s = store();
    s.renderer_property_blocks.erase(id);
    if (renderer::Renderer* r = bound(); r != nullptr && r->destroy_property_block(id)) return;
    s.property_blocks.erase(id);
}

void prune_dead_property_blocks() {
    Store& s = store();
    for (auto it = s.entity_property_blocks.begin(); it != s.entity_property_blocks.end();) {
        ecs::World* w = it->first.world;
        const ecs::Entity e = ecs::Entity::from_id(it->first.entity);
        if (w == nullptr || !w->alive(e) || !w->has<renderer::MaterialOverride>(e)) {
            destroy_native_property_block(it->second.block_id);
            it = s.entity_property_blocks.erase(it);
        } else {
            ++it;
        }
    }
}

std::int32_t renderer_property_block_begin(JageWorld* world, std::uint64_t entity, std::int32_t clear) {
    if (world == nullptr || entity == 0) return 0;
    ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (!w.alive(e)) return 0;
    Store& s = store();
    const EntityPropertyKey key{&w, entity};
    if (clear != 0) {
        if (w.has<renderer::MaterialOverride>(e)) w.remove(e, ecs::type_id<renderer::MaterialOverride>());
        if (const auto it = s.entity_property_blocks.find(key); it != s.entity_property_blocks.end()) {
            destroy_native_property_block(it->second.block_id);
            s.entity_property_blocks.erase(it);
        }
        return 1;
    }
    EntityPropertyRecord& rec = s.entity_property_blocks[key];
    if (rec.block_id == 0) {
        keep_world(w);
        if (renderer::Renderer* r = staged()) {
            rec.block_id = r->create_property_block();
            if (rec.block_id != 0) s.renderer_property_blocks.insert(rec.block_id);
        } else {
            rec.block_id = local_id();
            s.property_blocks.emplace(rec.block_id, renderer::PropertyBlock{});
        }
    }
    if (rec.block_id == 0) { s.entity_property_blocks.erase(key); return 0; }
    if (renderer::PropertyBlock* b = property_block(rec.block_id)) b->clear();
    rec.floats.clear();
    rec.colors.clear();
    rec.vectors.clear();
    rec.textures.clear();
    renderer::MaterialOverride ov{};
    ov.block = rec.block_id;
    (void)w.set<renderer::MaterialOverride>(e, ov);
    return 1;
}

std::int32_t renderer_property_block_set(JageWorld* world, std::uint64_t entity, std::uint32_t kind, const char* name, std::uint32_t n, const float* v, std::uint64_t tex) {
    if (world == nullptr || entity == 0 || n == 0) return 0;
    ecs::World& w = world_of(world);
    const auto it = store().entity_property_blocks.find(EntityPropertyKey{&w, entity});
    if (it == store().entity_property_blocks.end()) return 0;
    EntityPropertyRecord& rec = it->second;
    renderer::PropertyBlock* b = property_block(rec.block_id);
    if (b == nullptr) return 0;
    const std::string_view key = view(name, n);
    switch (kind) {
        case JAGE_MATERIAL_FLOAT:
            if (v == nullptr) return 0;
            rec.floats[std::string(key)] = v[0];
            b->set_float(key, v[0]);
            return 1;
        case JAGE_MATERIAL_COLOR:
            if (v == nullptr) return 0;
            rec.colors[std::string(key)] = schema::Color{v[0], v[1], v[2], v[3]};
            b->set_color(key, schema::Color{v[0], v[1], v[2], v[3]});
            return 1;
        case JAGE_MATERIAL_VECTOR:
            if (v == nullptr) return 0;
            rec.vectors[std::string(key)] = schema::Vec4{v[0], v[1], v[2], v[3]};
            b->set_vector(key, schema::Vec4{v[0], v[1], v[2], v[3]});
            return 1;
        case JAGE_MATERIAL_TEXTURE: {
            if (tex == 0) { rec.textures[std::string(key)] = 0; b->set_texture(key, std::string()); return 1; }
            renderer::Renderer* r = bound();
            bool refused = false;
            const std::string tkey = r != nullptr ? texture_key(*r, tex, "MaterialPropertyBlock.SetTexture", &refused) : renderer::Renderer::texture_reference(tex);
            if (refused) return 0;
            rec.textures[std::string(key)] = tex;
            b->set_texture(key, tkey);
            return 1;
        }
        default:
            return 0;
    }
}

std::uint64_t renderer_lod_choice(JageWorld* world, std::uint64_t entity) {
    if (!world || !entity || !world_of(world).alive(ecs::Entity::from_id(entity))) return 0;
    const auto* renderer = bound();
    if (!renderer) return 0;
    const auto choice = renderer->lod_choice(entity, world_of(world).id());
    return (std::uint64_t{choice.drawn + 1u} << 32) | (choice.wanted + 1u);
}

std::uint64_t renderer_property_block_snapshot(JageWorld* world, std::uint64_t entity, void** data) {
    if (data != nullptr) *data = nullptr;
    if (world == nullptr || entity == 0) return 0;
    ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (!w.alive(e) || !w.has<renderer::MaterialOverride>(e)) return 0;
    const auto it = store().entity_property_blocks.find(EntityPropertyKey{&w, entity});
    if (it == store().entity_property_blocks.end()) return 0;
    const EntityPropertyRecord& rec = it->second;
    const std::uint32_t count = static_cast<std::uint32_t>(rec.floats.size() + rec.colors.size() + rec.vectors.size() + rec.textures.size());
    if (count == 0) return 0;
    std::vector<std::uint8_t> buf;
    auto push = [&](const void* p, std::size_t sz) {
        const auto* bytes = static_cast<const std::uint8_t*>(p);
        buf.insert(buf.end(), bytes, bytes + sz);
    };
    push(&count, sizeof count);
    auto push_head = [&](std::uint32_t kind, const std::string& nm) {
        const auto len = static_cast<std::uint32_t>(nm.size());
        push(&kind, sizeof kind);
        push(&len, sizeof len);
        push(nm.data(), nm.size());
    };
    for (const auto& [k, f] : rec.floats) { push_head(JAGE_MATERIAL_FLOAT, k); push(&f, sizeof f); }
    for (const auto& [k, c] : rec.colors) { const float f[4] = {c.r, c.g, c.b, c.a}; push_head(JAGE_MATERIAL_COLOR, k); push(f, sizeof f); }
    for (const auto& [k, v] : rec.vectors) { const float f[4] = {v.x, v.y, v.z, v.w}; push_head(JAGE_MATERIAL_VECTOR, k); push(f, sizeof f); }
    for (const auto& [k, t] : rec.textures) { push_head(JAGE_MATERIAL_TEXTURE, k); push(&t, sizeof t); }
    return owned_array<std::uint8_t>(buf, data);
}

// ---- cameras ----

renderer::RenderSettings& camera_settings() {
    static auto* s = new renderer::RenderSettings();
    return *s;
}

renderer::RenderSettings settings() {
    renderer::RenderSettings s = camera_settings();
    s.width = host().width != 0 ? host().width : 1920;
    s.height = host().height != 0 ? host().height : 1080;
    jage::scripting::bindings::apply_script_settings(s);
    return s;
}

scene::Mat4 world_matrix(ecs::World& w, ecs::Entity e) {
    if (const auto* l = w.get_read<scene::LocalToWorld>(e)) return l->value;
    if (const auto* t = w.get_read<scene::Transform>(e)) return scene::local_matrix(*t);
    return scene::Mat4{};
}

std::uint32_t reflection_probe_render(JageWorld* world, std::uint64_t entity) {
    if (auto* r = staged(); r && world) return r->render_reflection_probe(world_of(world), entity);
    core::emit(core::Severity::Warning, "script-render", "reflection probe " + std::to_string(entity) + " needs a world with a renderer");
    return 0;
}

std::uint32_t reflection_probe_status(JageWorld* world, std::uint32_t request) {
    if (auto* r = staged(); r && world) return static_cast<std::uint32_t>(r->reflection_probe_status(request, world_of(world).id()));
    return 0;
}

std::int32_t camera_render(JageWorld* world, std::uint64_t camera) {
    renderer::Renderer* r = bound();
    if (r == nullptr) { need_renderer("Camera render"); return 0; }
    return r->render_camera(world_of(world), ecs::Entity::from_id(camera), settings()) ? 1 : 0;
}

void target_size(const renderer::Camera& c, std::uint32_t& w, std::uint32_t& h) {
    JageTextureInfo info{};
    if (c.target_texture.id != 0 && texture_info(c.target_texture.id, &info) != 0) { w = info.width; h = info.height; return; }
    const renderer::RenderSettings s = settings();
    w = s.width;
    h = s.height;
}

std::int32_t camera_math(JageWorld* world, std::uint64_t camera, std::uint32_t op, const float* in, float* out) {
    if (world == nullptr || out == nullptr) return 0;
    ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(camera);
    const auto* c = w.get_read<renderer::Camera>(e);
    if (c == nullptr) return 0;
    std::uint32_t tw = 0, th = 0;
    target_size(*c, tw, th);
    scene::Mat4 m = world_matrix(w, e);
    renderer::Camera view = *c;
    if (const auto* grid = w.get_read<scene::Camera2D>(e)) {
        if (renderer::fit_camera_2d(*grid, tw, th, view, m)) c = &view;
    }
    const renderer::PixelRect rect = renderer::camera_pixel_rect(*c, tw, th);
    const float aspect = renderer::camera_aspect(*c, tw, th);
    auto put3 = [&](const schema::Vec3& v) { out[0] = v.x; out[1] = v.y; out[2] = v.z; };
    auto ray = [&](const renderer::Ray& r) { out[0] = r.origin.x; out[1] = r.origin.y; out[2] = r.origin.z; out[3] = r.direction.x; out[4] = r.direction.y; out[5] = r.direction.z; };
    const schema::Vec3 p3 = in != nullptr ? schema::Vec3{in[0], in[1], in[2]} : schema::Vec3{};
    switch (op) {
        case JAGE_CAMERA_WORLD_TO_VIEWPORT: put3(renderer::world_to_viewport_point(*c, m, aspect, p3)); return 1;
        case JAGE_CAMERA_VIEWPORT_TO_WORLD: put3(renderer::viewport_to_world_point(*c, m, aspect, p3)); return 1;
        case JAGE_CAMERA_WORLD_TO_SCREEN: put3(renderer::world_to_screen_point(*c, m, tw, th, p3)); return 1;
        case JAGE_CAMERA_SCREEN_TO_WORLD: put3(renderer::screen_to_world_point(*c, m, tw, th, p3)); return 1;
        case JAGE_CAMERA_SCREEN_TO_RAY: ray(renderer::screen_point_to_ray(*c, m, tw, th, schema::Vec2{p3.x, p3.y})); return 1;
        case JAGE_CAMERA_VIEWPORT_TO_RAY: ray(renderer::viewport_point_to_ray(*c, m, aspect, schema::Vec2{p3.x, p3.y})); return 1;
        case JAGE_CAMERA_SCREEN_TO_VIEWPORT: put3(renderer::screen_to_viewport_point(*c, tw, th, p3)); return 1;
        case JAGE_CAMERA_VIEWPORT_TO_SCREEN: put3(renderer::viewport_to_screen_point(*c, tw, th, p3)); return 1;
        case JAGE_CAMERA_ASPECT: out[0] = aspect; return 1;
        case JAGE_CAMERA_TARGET_SIZE: out[0] = static_cast<float>(rect.width); out[1] = static_cast<float>(rect.height); return 1;
        default: return 0;
    }
}
std::uint64_t camera_main(JageWorld* world) { return world != nullptr ? renderer::main_camera(world_of(world)).id() : 0; }

std::int32_t renderer_bounds(JageWorld* world, std::uint64_t entity, float* out) {
    if (world == nullptr || out == nullptr) return 0;
    ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    const auto* mr = w.get_read<renderer::MeshRenderer>(e);
    if (mr == nullptr) return 0;
    JageMeshInfo info{};
    if (mesh_info(mr->mesh.id, &info) == 0) return 0;
    const scene::Mat4 m = world_matrix(w, e);
    schema::Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (int i = 0; i < 8; ++i) {
        const schema::Vec3 corner{(i & 1) != 0 ? info.max_x : info.min_x, (i & 2) != 0 ? info.max_y : info.min_y, (i & 4) != 0 ? info.max_z : info.min_z};
        const schema::Vec3 p = m.transform_point(corner);
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    out[0] = lo.x; out[1] = lo.y; out[2] = lo.z; out[3] = hi.x; out[4] = hi.y; out[5] = hi.z;
    return 1;
}

// ---- materials ----

std::int32_t material_asset_bind(std::uint64_t asset) {
    if (renderer::Renderer* r = staged(); r != nullptr && asset != 0 && !core::is_script_local_id(asset) && material_read_ready(asset) &&
        r->has_asset_material(asset, &store().stats.material_registry_wait_ns)) return 1;
    renderer::Renderer* r = bound();
    if (r == nullptr || asset == 0) return 0;
    if (r->awaiting_assets() && !core::is_script_local_id(asset)) return ask_material(*r, asset, "Material.FromAsset") ? 1 : 0;
    return bind_material_asset(*r, asset) ? 1 : 0;
}

const renderer::ProjectShaders::Entry* graph_shader(std::string_view name, bool diagnose) {
    static const renderer::ProjectShaders empty;
    const auto& table = host().project_shaders ? *host().project_shaders : empty;
    const auto* graph = table.find(name);
    if (diagnose && (!graph || (!graph->included && !host().built_project)) && store().shader_warnings.emplace(name).second)
        core::emit(core::Severity::Warning, "script-render", table.warning(name));
    return graph;
}

bool material_of_shader(std::string_view name, RuntimeMaterial& out) {
    renderer::ShaderByName s;
    if (renderer::find_shader(name, s)) out = RuntimeMaterial(s.library);
    else if (const auto* graph = graph_shader(name, false))
        out = RuntimeMaterial(graph->source, shadergraph::default_material(graph->source->graph, graph->reference, name));
    else return false;
    return true;
}

// a copy's textures come with the asset it was made of, at whatever remove
void note_copy_source(std::uint64_t copy, std::uint64_t from) {
    auto& sources = store().copy_sources;
    if (const auto it = sources.find(from); it != sources.end()) from = it->second;
    if (from != 0 && !core::is_script_local_id(from)) sources[copy] = from;
}

std::uint64_t material_create(const char* shader, std::uint32_t n, std::uint64_t from) {
    RuntimeMaterial made;
    if (n != 0 && from == 0 && !material_of_shader(view(shader, n), made))
        core::emit(core::Severity::Warning, "script-render", "material: no shader " + std::string(view(shader, n)) + "; a Lit material stands in");
    if (from != 0) {
        if (const auto read = read_material(from, "Material.Copy"); read.value != nullptr) made = *read.value;
        else if (renderer::Renderer* r = bound(); r != nullptr && r->skybox_material(from) != nullptr) made = RuntimeMaterial(*r->skybox_material(from));
        else if (const RuntimeMaterial* sky = r != nullptr && r->awaiting_assets() ? asset_material(from, "Material.Copy") : nullptr; sky != nullptr && sky->is_skybox()) made = *sky;
        else core::emit(core::Severity::Warning, "script-render", "material copy: the source material is not loaded; a Lit material stands in");
    }
    const std::uint64_t id = local_id();
    note_copy_source(id, from);
    if (renderer::Renderer* r = staged()) {
        (void)r->create_material("", made, id);
        if (from != 0) r->record_copy_after(id, from);
        store().renderer_materials.insert(id);
        return id;
    }
    store().materials.emplace(id, std::move(made));
    return id;
}
void material_destroy(std::uint64_t id) {
    store().renderer_materials.erase(id);
    store().copy_sources.erase(id);
    store().instanced.erase(id);
    store().object_names.erase(id);
    if (renderer::Renderer* r = bound(); r != nullptr && r->destroy_material(id)) return;
    store().materials.erase(id);
}
std::int32_t material_set(std::uint64_t id, std::uint32_t kind, const char* name, std::uint32_t n, const float* v) {
    if (v == nullptr) return 0;
    RuntimeMaterial* m = material(id, "Material.Set");
    if (m == nullptr) {
        core::emit(core::Severity::Warning, "script-render", "material set: unknown material " + describe_object(id) + " for property " + std::string(view(name, n)));
        return 0;
    }
    const std::string_view key = view(name, n);
    switch (kind) {
        case JAGE_MATERIAL_FLOAT: return m->set_float(key, v[0]) ? 1 : 0;
        case JAGE_MATERIAL_COLOR: return m->set_color(key, schema::Color{v[0], v[1], v[2], v[3]}) ? 1 : 0;
        case JAGE_MATERIAL_VECTOR: return m->set_vector(key, schema::Vec4{v[0], v[1], v[2], v[3]}) ? 1 : 0;
        default: return 0;
    }
}
std::int32_t material_get(std::uint64_t id, std::uint32_t kind, const char* name, std::uint32_t n, float* out) {
    if (out == nullptr) return 0;
    const std::string_view key = view(name, n);
    auto read_from = [&](const RuntimeMaterial& m) -> std::int32_t {
        switch (kind) {
            case JAGE_MATERIAL_FLOAT: return m.get_float(key, out[0]) ? 1 : 0;
            case JAGE_MATERIAL_COLOR: { schema::Color c; if (!m.get_color(key, c)) return 0; out[0] = c.r; out[1] = c.g; out[2] = c.b; out[3] = c.a; return 1; }
            case JAGE_MATERIAL_VECTOR: { schema::Vec4 c; if (!m.get_vector(key, c)) return 0; out[0] = c.x; out[1] = c.y; out[2] = c.z; out[3] = c.w; return 1; }
            default: return 0;
        }
    };
    if (const auto read = read_material(id, "Material.Get"); read.value != nullptr) return read_from(*read.value);
    if (renderer::Renderer* r = bound()) {
        if (const RuntimeMaterial* g = r->graph_material_asset_or_hurry(id)) return read_from(*g);
        if (const renderer::MaterialAsset* a = r->material_asset_or_hurry(id)) { const RuntimeMaterial copy(*a); return read_from(copy); }
        if (const renderer::SkyboxMaterial* sky = r->skybox_material(id)) { const RuntimeMaterial copy(*sky); return read_from(copy); }
    }
    return 0;
}
std::int32_t material_set_texture(std::uint64_t id, const char* slot, std::uint32_t n, std::uint64_t tex) {
    RuntimeMaterial* m = material(id, "Material.SetTexture");
    if (m == nullptr) return 0;
    if (tex == 0) return m->set_texture(view(slot, n), std::string()) ? 1 : 0;
    renderer::Renderer* r = bound();
    bool refused = false;
    const std::string key = r != nullptr ? texture_key(*r, tex, "Material.SetTexture", &refused) : renderer::Renderer::texture_reference(tex);
    if (refused) return 0;
    return m->set_texture(view(slot, n), key) ? 1 : 0;
}
std::int32_t material_keyword(std::uint64_t id, const char* kw, std::uint32_t n, std::int32_t on) {
    if (on < 0) {
        const auto read = read_material(id, "Material.Keyword");
        return read.value != nullptr && read.value->keyword(view(kw, n)) ? 1 : 0;
    }
    RuntimeMaterial* m = material(id, "Material.Keyword");
    if (m == nullptr) return 0;
    return m->set_keyword(view(kw, n), on != 0) ? 1 : 0;
}
std::int32_t material_set_queue(std::uint64_t id, std::int32_t queue) {
    RuntimeMaterial* m = material(id, "Material.RenderQueue");
    if (m == nullptr) return 0;
    m->set_render_queue(queue);
    return 1;
}
std::uint64_t material_instance(JageWorld* world, std::uint64_t entity) {
    if (world == nullptr) return 0;
    ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    const renderer::MeshRenderer* read = w.get_read<renderer::MeshRenderer>(e);
    if (read == nullptr) return 0;
    if (store().instanced.contains(read->material.id)) return read->material.id;
    const std::uint64_t id = local_id();
    note_copy_source(id, read->material.id);
    if (renderer::Renderer* r = bound()) {
        if (const std::uint64_t from = read->material.id; r->awaiting_assets() && from != 0 && r->runtime_material(from) == nullptr) (void)know_material(*r, from, "Renderer.material");
        const std::uint64_t made = r->instance_material(w, e, id);
        if (made == 0) return 0;
        store().renderer_materials.insert(made);
        store().instanced.insert(made);
        return made;
    }
    RuntimeMaterial copy;
    if (const RuntimeMaterial* src = material(read->material.id)) copy = *src;
    else core::emit(core::Severity::Warning, "script-render", "material instance: the entity's material is not loaded; a Lit material stands in");
    store().materials.emplace(id, std::move(copy));
    w.get<renderer::MeshRenderer>(e)->material.id = id;
    store().instanced.insert(id);
    return id;
}
// Particle systems (manual chapter 31): the world's VFX system plays, stops and emits
std::uint32_t particles_emit(JageWorld* world, std::uint64_t entity, const float* v, std::uint32_t flags, std::uint32_t count) {
    if (world == nullptr) return 0;
    ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (!w.has<vfx::ParticleEmitter>(e)) return 0;
    if (v != nullptr && (flags & JAGE_EMIT_BURST) != 0 && (flags & JAGE_EMIT_POSITION) != 0) return vfx::system_for(w).burst_at(e, {v[0], v[1], v[2]}, {v[3], v[4], v[5]}, v[13], v[14]);
    if (v != nullptr && (flags & JAGE_EMIT_BURST) != 0) return vfx::system_for(w).burst(e, v[13], v[14], (flags & JAGE_EMIT_CHILDREN) != 0);
    vfx::EmitValues values;
    if (v != nullptr) {
        values.has_position = (flags & JAGE_EMIT_POSITION) != 0; values.position = {v[0], v[1], v[2]};
        values.has_velocity = (flags & JAGE_EMIT_VELOCITY) != 0; values.velocity = {v[3], v[4], v[5]};
        values.has_size = (flags & JAGE_EMIT_SIZE) != 0; values.size = v[6];
        values.has_lifetime = (flags & JAGE_EMIT_LIFETIME) != 0; values.lifetime = v[7];
        values.has_color = (flags & JAGE_EMIT_COLOR) != 0; values.color = {v[8], v[9], v[10], v[11]};
        values.has_rotation = (flags & JAGE_EMIT_ROTATION) != 0; values.rotation = v[12];
    }
    values.apply_shape = (flags & JAGE_EMIT_SHAPE) != 0;
    return vfx::system_for(w).emit(e, count, &values);
}
std::int32_t graph_property(JageWorld* world, std::uint64_t entity, std::uint64_t property, std::uint32_t op, std::uint32_t type, void* data, std::uint32_t size) {
    using Kind = vfx::graph::PropertyType;
    if (!world || op > 3) return 0;
    auto& w = world_of(world);
    const auto e = ecs::Entity::from_id(entity);
    const auto* graph = w.get_read<vfx::ParticleGraph>(e);
    const auto key = schema::intern_text(schema::StringId{property});
    if (!graph || key.empty()) return 0;
    const auto binding = vfx::resolve_graph(graph->asset.id);
    if (!binding || !binding->ok) return 0;
    const auto* p = binding->graph.find_property(key);
    if (!p || !p->exposed) return 0;
    if (op == 0) return 1;
    if (op == 3) return vfx::clear_graph_property(w, e, key) ? 1 : 0;
    if (!data) return 0;
    const auto kind = p->type;
    const bool texture = kind == Kind::Texture2D || kind == Kind::Texture3D || kind == Kind::Cubemap;
    if (type != static_cast<std::uint32_t>(texture ? Kind::Texture2D : kind)) return 0;
    const auto id = schema::intern(p->id);
    const auto* curves = w.get_read<vfx::ParticleGraphCurves>(e);
    if (kind == Kind::Curve) {
        if (size % sizeof(vfx::CurveKey)) return 0;
        const auto count = size / sizeof(vfx::CurveKey);
        if (op == 2) {
            vfx::ParticleCurve value;
            if (count > std::size(value.keys)) return 0;
            value.count = static_cast<std::uint8_t>(count);
            value.mode = vfx::ParticleCurveMode::Curve;
            std::memcpy(value.keys, data, size);
            for (std::size_t i = 0; i < count; ++i) {
                const auto& k = value.keys[i];
                if (!std::isfinite(k.time) || !std::isfinite(k.value) || !std::isfinite(k.in_tangent) || !std::isfinite(k.out_tangent) ||
                    (i && k.time <= value.keys[i - 1].time)) return 0;
            }
            return vfx::set_graph_curve(w, e, key, value) ? 1 : 0;
        }
        std::span<const vfx::CurveKey> keys = p->value.curve;
        if (curves) for (const auto& entry : curves->curves) if (entry.property == id) {
            if (entry.curve.count > std::size(entry.curve.keys)) return 0;
            keys = {entry.curve.keys, entry.curve.count};
        }
        if (count < keys.size()) return 0;
        if (!keys.empty()) std::memcpy(data, keys.data(), keys.size_bytes());
        return 1 + static_cast<std::int32_t>(keys.size());
    }
    if (kind == Kind::Gradient) {
        vfx::ParticleGradientKeys value;
        if (size != sizeof(value)) return 0;
        if (op == 2) {
            std::memcpy(&value, data, size);
            if (value.color_count > std::size(value.colors) || value.alpha_count > std::size(value.alphas)) return 0;
            return vfx::set_graph_gradient(w, e, key, value) ? 1 : 0;
        }
        const auto& g = p->value.gradient;
        if (g.colors.size() > std::size(value.colors) || g.alphas.size() > std::size(value.alphas)) return 0;
        value.color_count = static_cast<std::uint8_t>(g.colors.size());
        value.alpha_count = static_cast<std::uint8_t>(g.alphas.size());
        value.stepped = g.stepped;
        std::copy(g.colors.begin(), g.colors.end(), value.colors);
        std::copy(g.alphas.begin(), g.alphas.end(), value.alphas);
        if (curves) for (const auto& entry : curves->gradients) if (entry.property == id) value = entry.gradient;
        std::memcpy(data, &value, size);
        return 1;
    }
    if (texture || kind == Kind::Mesh || kind == Kind::PointCache) {
        if (size != sizeof(std::uint64_t)) return 0;
        auto asset = assets::AssetId::parse(p->value.asset).value;
        if (op == 2) {
            std::memcpy(&asset, data, size);
            return vfx::set_graph_asset(w, e, key, asset) ? 1 : 0;
        }
        for (const auto& ref : binding->references) if (ref.first == p->value.asset) asset = ref.second;
        for (const auto& entry : graph->overrides) if (entry.property == id)
            asset = texture ? entry.texture.id : kind == Kind::Mesh ? entry.mesh.id : entry.point_cache.id;
        std::memcpy(data, &asset, size);
        return 1;
    }
    const auto lanes = vfx::graph::component_count(vfx::graph::property_port_type(kind));
    if (lanes == 0 || lanes > 4 || size != lanes * sizeof(double)) return 0;
    if (op == 2) {
        double values[4]{};
        std::memcpy(values, data, size);
        for (double n : values) if (!std::isfinite(n) || std::abs(n) > static_cast<double>(std::numeric_limits<float>::max())) return 0;
        return vfx::set_graph_property(w, e, key, {values, lanes}) ? 1 : 0;
    }
    std::vector<double> values;
    if (!vfx::graph_property(w, e, key, values) || values.size() != lanes) return 0;
    std::memcpy(data, values.data(), size);
    return 1;
}

std::int32_t graph_event(JageWorld* world, std::uint64_t entity, std::uint64_t name) {
    const auto text = schema::intern_text(schema::StringId{name});
    return world && !text.empty() && vfx::send_graph_event(world_of(world), ecs::Entity::from_id(entity), text) ? 1 : 0;
}

std::int32_t graph_alive(JageWorld* world, std::uint64_t entity, std::uint32_t system) {
    if (!world || presentation_refused(nullptr, "ParticleGraphs.AliveCount")) return -1;
    const auto& w = world_of(world);
    const auto e = ecs::Entity::from_id(entity);
    if (!w.has<vfx::ParticleGraph>(e)) return -1;
    return static_cast<std::int32_t>(system == UINT32_MAX ? vfx::graph_alive(w, e) : vfx::graph_alive(w, e, system));
}

std::int32_t particles_control(JageWorld* world, std::uint64_t entity, std::uint32_t op, std::uint32_t with_children, float seconds) {
    if (world == nullptr) return 0;
    ecs::World& w = world_of(world);
    switch (op) {
        case JAGE_PARTICLES_DECALS_OFF: vfx::system_for(w).set_decals(false); return 1;
        case JAGE_PARTICLES_DECALS_ON: vfx::system_for(w).set_decals(true); return 1;
        case JAGE_PARTICLES_DECALS_CLEAR: vfx::system_for(w).clear_decals(); return 1;
        case JAGE_PARTICLES_DECALS_COUNT: if (presentation_refused(nullptr, "Particles.CollisionDecalCount")) return 0; return static_cast<std::int32_t>(vfx::system_for(w).decal_count());
        default: break;
    }
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (!w.has<vfx::ParticleEmitter>(e) && !w.has<vfx::ParticleGraph>(e)) return 0;
    vfx::System& sys = vfx::system_for(w);
    const bool children = with_children != 0;
    switch (op) {
        case JAGE_PARTICLES_PLAY: sys.play(e, children); break;
        case JAGE_PARTICLES_STOP: sys.stop(e, children, false); break;
        case JAGE_PARTICLES_STOP_CLEAR: sys.stop(e, children, true); break;
        case JAGE_PARTICLES_CLEAR: sys.clear(e, children); break;
        case JAGE_PARTICLES_PAUSE: sys.pause(e, children); break;
        case JAGE_PARTICLES_SIMULATE_RESTART: sys.simulate(e, seconds, children, true); break;
        case JAGE_PARTICLES_SIMULATE_ON: sys.simulate(e, seconds, children, false); break;
        default: return 0;
    }
    return 1;
}
std::int32_t particles_state(JageWorld* world, std::uint64_t entity, float* out) {
    if (world == nullptr || out == nullptr) return 0;
    if (presentation_refused(nullptr, "Particles.IsPlaying, IsPaused, IsStopped, IsEmitting, IsAlive, Time, Count, GetParticles and RandomSeed")) return 0;
    ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    const auto* main = w.get_read<vfx::ParticleEmitter>(e);
    if (main == nullptr) return 0;
    const auto* st = w.get_read<vfx::ParticleState>(e);
    const auto* data = w.get_read<vfx::ParticleData>(e);
    out[0] = st != nullptr ? st->time : 0;
    out[1] = st != nullptr ? static_cast<float>(st->elapsed) : 0;
    out[2] = data != nullptr ? static_cast<float>(data->particles.size()) : 0;
    const bool playing = st != nullptr ? st->playing : main->playing;
    out[3] = st != nullptr && st->emitting && playing ? 1.0f : 0.0f;
    out[4] = st != nullptr && st->paused ? 1.0f : 0.0f;
    out[5] = playing ? 1.0f : 0.0f;
    out[6] = st != nullptr && st->on_gpu ? 1.0f : 0.0f;
    out[7] = std::bit_cast<float>(st != nullptr && st->playing ? st->seed : main->seed);  // every bit of the seed
    return 1;
}
// the strict stop count: what gameplay reads instead of the drawing (manual 31, "Stop actions")
std::int32_t particles_stop(JageWorld* world, std::uint64_t entity, std::int64_t* out) {
    if (world == nullptr || out == nullptr) return 0;
    const ecs::World& w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (!w.has<vfx::ParticleEmitter>(e) && !w.has<vfx::ParticleGraph>(e)) return 0;
    const vfx::System* sys = vfx::system_of(w);
    out[0] = vfx::stop_finished(w, e) ? 1 : 0;
    out[1] = vfx::stop_ticks_remaining(w, e);
    out[2] = sys != nullptr ? sys->base_hz() : 60;
    return 1;
}
// Library aliases win over project menu names.
std::uint32_t shader_find(const char* name, std::uint32_t n, char* out, std::uint32_t cap) {
    renderer::ShaderByName s;
    const std::string_view key = view(name, n);
    if (renderer::find_shader(key, s)) (void)copy_out(s.name, out, cap);
    else if (graph_shader(key, true)) (void)copy_out(key, out, cap);
    else return 0;
    return 1u;
}
std::int32_t volume_profile_bind(std::uint64_t id, const char* json, std::uint32_t n) {
    core::json::Value v;
    core::json::ParseError perr;
    renderer::VolumeProfile profile;
    std::string error;
    if (id == 0 || !core::json::parse(view(json, n), v, perr) || !profile.from_json(v, error)) {
        core::emit(core::Severity::Error, "script-render", "volume profile: " + (error.empty() ? std::string("the JSON does not parse") : error));
        return 0;
    }
    store().volume_profiles[id] = profile;
    if (renderer::Renderer* r = staged()) { r->volumes().bind_profile(id, profile); r->own_asset(id, renderer::Renderer::AssetOwner::Caller); }
    return 1;
}
std::int32_t material_set_string(std::uint64_t id, const char* name, std::uint32_t name_len, const char* value, std::uint32_t value_len) {
    RuntimeMaterial* m = material(id, "Material.SetString");
    if (m == nullptr) return 0;
    return m->set_string(view(name, name_len), view(value, value_len)) ? 1 : 0;
}
std::uint32_t material_get_string(std::uint64_t id, const char* name, std::uint32_t name_len, char* out, std::uint32_t cap) {
    const std::string_view key = view(name, name_len);
    std::string value;
    auto read_from = [&](const RuntimeMaterial& m) -> std::uint32_t {
        if (!m.get_string(key, value)) return 0;
        return copy_out(value, out, cap);
    };
    if (const auto read = read_material(id, "Material.GetString"); read.value != nullptr) return read_from(*read.value);
    if (renderer::Renderer* r = staged()) {
        if (const renderer::MaterialAsset* a = r->material_asset_or_hurry(id)) { const RuntimeMaterial copy(*a); return read_from(copy); }
    }
    return 0;
}
std::int32_t diffusion_profile_bind(const char* key, std::uint32_t key_len, const char* json, std::uint32_t json_len) {
    const std::string_view k = view(key, key_len);
    core::json::Value v;
    core::json::ParseError perr;
    renderer::DiffusionProfile profile;
    std::string error;
    if (k.empty() || !core::json::parse(view(json, json_len), v, perr) || !profile.from_json(v, error)) {
        core::emit(core::Severity::Error, "script-render", "diffusion profile: " + (error.empty() ? std::string("the JSON does not parse") : error));
        return 0;
    }
    store().diffusion_profiles[std::string(k)] = profile;
    if (renderer::Renderer* r = staged()) r->materials().bind_diffusion_profile(k, profile, &r->textures());
    return 1;
}

// 1 for a name no shader has; the library's shaders are the engine's own, compiled with it
std::int32_t shader_error(const char* name, std::uint32_t n, char* out, std::uint32_t cap) {
    renderer::ShaderByName s;
    return !renderer::find_shader(view(name, n), s) && !graph_shader(view(name, n), false) && copy_out("no such shader", out, cap) != 0 ? 1 : 0;
}

// the name of a material's shader as Shader.Find knows it (Material.shader): a runtime material, or an asset's file
std::uint32_t material_shader(std::uint64_t id, char* out, std::uint32_t cap) {
    std::string graph, shader;
    if (const auto read = read_material(id, "Material.Shader"); read.value != nullptr) {
        const RuntimeMaterial* m = read.value;
        if (m->is_graph()) return copy_out(renderer::graph_menu_name(m->graph()->graph), out, cap);
        shader = std::string(m->shader());
    } else if (core::on_frame_thread() && (store().material_reads.contains(id) || store().failed_imports.contains(id))) return 0;
    else if (renderer::Renderer* r = bound(); r != nullptr && r->skybox_material(id) != nullptr) {
        shader = r->skybox_material(id)->shader;
    } else if (!core::is_script_local_id(id)) {
        if (const std::string file = asset_file(id); !file.empty()) {
            std::string text;
            core::json::ParseError error;
            core::json::Value v;
            if (platform::read_text(file, text) && core::json::parse(text, v, error)) {
                if (const core::json::Value* g = v.find("graph"); g != nullptr && g->type() == core::json::Type::String) graph = g->as_string();
                else if (const core::json::Value* s = v.find("shader"); s != nullptr && s->type() == core::json::Type::String) shader = s->as_string();
            }
        }
    }
    if (!graph.empty() && host().project_shaders)
        for (const auto& [name, entry] : host().project_shaders->graphs) if (entry.reference == graph) return copy_out(name, out, cap);
    if (shader.empty()) return 0;
    const std::string_view unity = renderer::urp_unity_shader(shader);
    return copy_out(unity.empty() ? std::string_view(shader) : unity, out, cap);
}

std::int32_t material_is_skybox(std::uint64_t id) {
    if (id == 0) return 1;
    std::string shader;
    // off the frame a sky's file name answers, before anything here reads the document
    if (renderer::Renderer* r = bound(); r != nullptr && r->awaiting_assets() && !core::is_script_local_id(id) && r->runtime_material(id) == nullptr && !r->asset_bound_now(id)) {
        assets::Database* db = database(project_folder());
        if (const auto rec = db != nullptr ? db->find(assets::AssetId{id}) : nullptr; rec != nullptr && rec->path.ends_with(".skybox.json")) {
            (void)ask_material(*r, id, "Environments.SetSkybox");
            return 1;
        }
    }
    if (const RuntimeMaterial* m = material(id, "Environments.SetSkybox")) {
        if (m->is_skybox()) return 1;
        shader = m->is_graph() ? std::string("ShaderGraph") : std::string(m->shader());
    } else if (renderer::Renderer* r = bound()) {
        if (r->skybox_material(id) != nullptr) return 1;
        if (const renderer::MaterialAsset* a = r->material_asset(id)) shader = a->shader;
        else if (r->graph_material_asset(id) != nullptr) shader = "ShaderGraph";
        else if (!core::is_script_local_id(id) && r->awaiting_assets()) {
            (void)ask_material(*r, id, "Environments.SetSkybox");
            if (const RuntimeMaterial* read = asset_material(id, "Environments.SetSkybox")) shader = read->is_graph() ? std::string("ShaderGraph") : std::string(read->shader());
        }
        else if (!core::is_script_local_id(id) && bind_material_asset(*r, id, "Environments.SetSkybox") && r->skybox_material(id) != nullptr) return 1;
        else if (const renderer::MaterialAsset* a2 = r->material_asset(id)) shader = a2->shader;
        else if (r->graph_material_asset(id) != nullptr) shader = "ShaderGraph";
    } else if (!core::is_script_local_id(id)) {
        if (const std::string file = asset_file(id); !file.empty()) {
            std::string text;
            core::json::ParseError error;
            core::json::Value v;
            if (platform::read_text(file, text) && core::json::parse(text, v, error)) {
                if (const core::json::Value* s = v.find("shader"); s != nullptr && s->type() == core::json::Type::String) shader = s->as_string();
            }
        }
    }
    if (!shader.empty() && renderer::SkyboxMaterial::is_skybox_shader(shader)) return 1;
    core::emit(core::Severity::Warning, "script-render",
        "Environments.SetSkybox: material " + describe_object(id) + " (shader '" + (shader.empty() ? std::string("unknown") : shader) + "') is not a sky shader; only a sky material draws as Environment.skybox");
    return 0;
}

void forget_global_texture(std::string_view name) {
    auto& textures = store().global_textures;
    if (const auto it = textures.find(name); it != textures.end()) textures.erase(it);
}

std::int32_t set_global(const char* name, std::uint32_t n, const float* v) {
    if (v == nullptr) return 0;
    forget_global_texture(view(name, n));
    if (const auto it = store().global_arrays.find(view(name, n)); it != store().global_arrays.end()) store().global_arrays.erase(it);
    const schema::Vec4 value{v[0], v[1], v[2], v[3]};
    const auto [at, fresh] = store().globals.try_emplace(std::string(view(name, n)), value);
    if (fresh || std::memcmp(&at->second, &value, sizeof value) != 0) ++store().globals_revision;
    at->second = value;
    if (renderer::Renderer* r = staged()) r->set_global_vector(view(name, n), v);
    return 1;
}

std::int32_t set_global_vectors(const char* name, std::uint32_t n, const float* v, std::uint32_t count) {
    if (v == nullptr && count != 0) return 0;
    forget_global_texture(view(name, n));
    if (const auto it = store().globals.find(view(name, n)); it != store().globals.end()) store().globals.erase(it);
    const auto [at, fresh] = store().global_arrays.try_emplace(std::string(view(name, n)));
    std::vector<float>& a = at->second;
    const std::size_t floats = static_cast<std::size_t>(count) * 4;
    if (fresh || a.size() != floats || (floats != 0 && std::memcmp(a.data(), v, floats * sizeof(float)) != 0)) ++store().globals_revision;
    a.assign(v, v + floats);
    if (renderer::Renderer* r = staged()) r->set_global_vectors(view(name, n), a);
    return 1;
}
// a global texture binds by its bindless index once the renderer holds it (a texture asset loads first)
bool apply_global_texture(renderer::Renderer& r, std::string_view name, std::uint64_t id) {
    std::uint32_t index = 0, w = 1, h = 1;
    if (id != 0) {
        index = r.texture_index(id);
        if (index == 0 && r.runtime_texture(id) != nullptr && r.apply_texture(id)) index = r.texture_index(id);
        if (const renderer::RuntimeTexture* t = r.runtime_texture(id)) {
            w = t->width(); h = t->height();
            r.textures().set_sampler_settings(renderer::Renderer::texture_reference(id), t->sampler);
        } else if (const auto size = r.render_texture_size(id); size[0] != 0) {
            w = size[0]; h = size[1];
        } else if (index == 0) {
            bool refused = false;
            const std::string key = texture_key(r, id, "ShaderGlobals.SetTexture", &refused);
            if (refused) return false;
            index = r.textures().find(key);
            if (index == 0) return false;
            const auto stored = r.textures().size(key);
            w = stored[0]; h = stored[1];
        }
        if (index == 0) return false;
    }
    r.set_global_texture(name, index, w, h);
    return true;
}
std::uint32_t camera_rendered(std::uint64_t* out, std::uint32_t cap) {
    renderer::Renderer* r = staged();
    if (r == nullptr) return 0;
    const std::vector<std::uint64_t> ids = r->take_rendered_cameras();
    if (out != nullptr) std::copy_n(ids.begin(), std::min<std::size_t>(ids.size(), cap), out);
    return static_cast<std::uint32_t>(std::min<std::size_t>(ids.size(), out != nullptr ? cap : ids.size()));
}
std::uint32_t render_stats(char* out, std::uint32_t cap) {
    const renderer::Renderer* r = staged();
    const std::string text = r != nullptr ? core::json::write(renderer::store_stats_json(r->published_stats())) : std::string("{}");
    if (out != nullptr && cap != 0) std::memcpy(out, text.data(), std::min<std::size_t>(text.size(), cap));
    return static_cast<std::uint32_t>(text.size());
}
std::int32_t set_global_texture(const char* name, std::uint32_t n, std::uint64_t texture) {
    Store& s = store();
    const std::string_view key = view(name, n);
    const auto it = s.global_textures.find(key);
    if (it == s.global_textures.end() || it->second.id != texture || !it->second.resolved || !s.asset_textures.contains(texture)) ++s.globals_revision;
    if (it != s.global_textures.end() && it->second.id == texture && it->second.resolved && host().gate != nullptr &&
        staged() != nullptr && s.asset_textures.contains(texture)) {
        it->second.pending = true;
        s.globals_pending = true;
        return 1;
    }
    renderer::Renderer* r = bound();
    const bool resolved = r != nullptr && apply_global_texture(*r, key, texture);
    if (const auto v = s.globals.find(key); v != s.globals.end()) s.globals.erase(v);
    if (const auto v = s.global_arrays.find(key); v != s.global_arrays.end()) s.global_arrays.erase(v);
    s.global_textures[std::string(key)] = {texture, resolved, false};
    return 1;
}

std::uint32_t mesh_get_snapshot(std::uint64_t id, std::uint32_t attribute, std::uint32_t submesh, void** data) {
    if (data != nullptr) *data = nullptr;
    DynamicMesh* m = mesh(id, "Mesh.Get");
    if (m == nullptr) return 0;
    switch (attribute) {
        case JAGE_MESH_POSITIONS: return static_cast<std::uint32_t>(owned_array(m->positions(), data));
        case JAGE_MESH_NORMALS: return static_cast<std::uint32_t>(owned_array(m->normals(), data));
        case JAGE_MESH_TANGENTS: return static_cast<std::uint32_t>(owned_array(m->tangents(), data));
        case JAGE_MESH_COLORS: return static_cast<std::uint32_t>(owned_array(m->colors(), data));
        case JAGE_MESH_INDICES: return static_cast<std::uint32_t>(owned_array(m->indices(submesh), data));
        default:
            if (attribute >= JAGE_MESH_UV0 && attribute < JAGE_MESH_UV0 + DynamicMesh::kUvChannels) return static_cast<std::uint32_t>(owned_array(m->uvs(attribute - JAGE_MESH_UV0), data));
            if (attribute >= JAGE_MESH_UV4_0 && attribute < JAGE_MESH_UV4_0 + DynamicMesh::kUvChannels) return static_cast<std::uint32_t>(owned_array(m->uvs4(attribute - JAGE_MESH_UV4_0), data));
            return 0;
    }
}
std::uint32_t mesh_lods_snapshot(std::uint64_t id, std::uint32_t submesh, void** data) {
    std::vector<std::uint32_t> words;
    if (DynamicMesh* m = mesh(id))
        for (const renderer::LodRange& r : m->lods(submesh)) { words.push_back(r.start); words.push_back(r.count); }
    return static_cast<std::uint32_t>(owned_array<std::uint32_t>(words, data) / 2);
}
std::uint64_t texture_encode_file_snapshot(std::uint64_t id, void** data) {
    if (data != nullptr) *data = nullptr;
    RuntimeTexture copy;
    {
        const std::lock_guard lock(services_mutex());
        const auto* t = texture(id);
        if (!t) return 0;
        copy = *t;
    }
    const auto bytes = copy.encode_texture();
    return owned_array<std::uint8_t>(bytes, data);
}
std::uint64_t texture_encode_png_snapshot(std::uint64_t id, void** data) {
    if (data != nullptr) *data = nullptr;
    const std::vector<std::uint8_t> png = texture_png(id);
    if (png.empty()) return 0;
    return owned_array<std::uint8_t>(png, data);
}

}  // namespace

bool texture_rgba8(std::uint64_t id, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>* rgba) {
    if (RuntimeTexture* t = texture(id)) {
        width = t->width();
        height = t->height();
        if (rgba != nullptr) {
            const std::vector<renderer::Color32> px = t->get_pixels32();
            rgba->resize(px.size() * 4);
            std::memcpy(rgba->data(), px.data(), rgba->size());
        }
        return true;
    }
    return false;
}

std::uint64_t texture_version(std::uint64_t id) noexcept {
    RuntimeTexture* t = texture(id);
    return t != nullptr ? t->pixels_version() : 0;
}

std::span<const std::uint8_t> RuntimePixels::bytes() {
    if (renderer::texture_layout(texture->format()).channels == 4) return texture->bytes();
    expanded = texture->rgba8().pixels;
    return expanded;
}

bool runtime_texture_pixels(std::uint64_t id, RuntimePixels& out) noexcept {
    RuntimeTexture* t = texture(id);
    if (t == nullptr || t->width() == 0 || t->height() == 0) return false;
    out.texture = t;
    out.width = t->width();
    out.height = t->height();
    out.rgba_float = t->format() == renderer::TextureFormat::RGBAFloat;
    return true;
}

bool render_texture_declared(std::uint64_t id, std::uint32_t& width, std::uint32_t& height) {
    if (id == 0) return false;
    Store& s = store();
    if (const auto it = s.render_textures.find(id); it != s.render_textures.end()) {
        width = it->second[0];
        height = it->second[1];
        return width != 0 && height != 0;
    }
    if (const auto it = s.textures.find(id); it != s.textures.end() && it->second.render) {
        width = it->second.width;
        height = it->second.height;
        return width != 0 && height != 0;
    }
    if (renderer::Renderer* r = host().renderer; r != nullptr) {
        const auto size = r->drawable_texture_size(id);
        if (size[0] != 0 && size[1] != 0) { width = size[0]; height = size[1]; return true; }
    }
    if (core::is_script_local_id(id)) return false;
    const AssetStamp now = asset_stamp();
    if (now != s.declared_rt_stamp) {
        s.declared_render_textures.clear();
        s.declared_rt_stamp = now;
    }
    if (const auto it = s.declared_render_textures.find(id); it != s.declared_render_textures.end()) {
        if (!it->second.valid) return false;
        width = it->second.width;
        height = it->second.height;
        return true;
    }
    Store::DeclaredRenderTexture rec{};
    std::string path;
    if (asset_path_of_id(id, path) && path.ends_with(".rendertexture.json")) {
        std::vector<std::uint8_t> bytes;
        core::json::Value v;
        core::json::ParseError perr;
        std::string rerr;
        std::uint32_t w = 0, h = 0;
        if (asset_read_by_id(id, bytes) &&
            core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, perr) &&
            renderer::parse_render_texture_asset(v, w, h, rerr) && w != 0 && h != 0) {
            rec = {true, w, h};
        }
    }
    s.declared_render_textures[id] = rec;
    if (!rec.valid) return false;
    width = rec.width;
    height = rec.height;
    return true;
}

bool is_render_texture(std::uint64_t id) noexcept {
    std::uint32_t w = 0, h = 0;
    return render_texture_declared(id, w, h);
}

bool render_texture_extent(std::uint64_t id, std::uint32_t& width, std::uint32_t& height) noexcept {
    if (render_texture_declared(id, width, height)) return true;
    if (renderer::Renderer* r = host().renderer; r != nullptr) {
        const auto size = r->drawable_texture_size(id);
        if (size[0] != 0 && size[1] != 0) {
            width = size[0];
            height = size[1];
            return true;
        }
    }
    if (RuntimeTexture* t = texture(id)) { width = t->width(); height = t->height(); return width != 0 && height != 0; }
    return false;
}

rhi::TextureHandle render_texture_handle(std::uint64_t id) noexcept {
    renderer::Renderer* r = host().renderer;
    if (r == nullptr) return rhi::TextureHandle{};
    if (const rhi::TextureHandle rt = r->render_texture_target(id).texture; rt.valid()) return rt;
    return r->drawable_texture_handle(id);
}

// the project's values a system has not set; a texture that is not there leaves the graph's default
void apply_project_globals(renderer::Renderer& r) {
    Store& s = store();
    s.project_globals_open = 0;
    for (const auto& [name, g] : s.project_globals) {
        if (s.globals.contains(name) || s.global_arrays.contains(name) || s.global_textures.contains(name)) continue;
        const bool missed = s.missing_textures.contains(g.texture);
        if (renderer::apply_shader_global(r, name, g, &apply_global_texture)) continue;
        ++s.project_globals_open;
        r.clear_global(name);  // the graph's default, not the texture it had before
        if (!missed) { s.missing_textures.erase(g.texture); s.refused_textures.erase(g.texture); }  // a script's own call looks for itself
    }
}

// A run's values leave the renderer it drew with, or the next one bound, which has none of them.
void end_run_globals(renderer::Renderer& r) {
    Store& s = store();
    for (const std::string& name : std::exchange(s.globals_to_end, {}))
        if (!s.globals.contains(name) && !s.global_arrays.contains(name) && !s.global_textures.contains(name)) r.clear_global(name);
    apply_project_globals(r);
}

bool render_retry_project_globals() {
    Store& s = store();
    const std::size_t open = s.project_globals_open;
    if (open == 0) return false;
    renderer::Renderer* r = bound();
    if (r == nullptr) return false;
    for (const auto& [name, g] : s.project_globals) if (g.kind == renderer::ShaderGlobalKind::Texture) { s.missing_textures.erase(g.texture); s.refused_textures.erase(g.texture); }
    s.looking_again = true;
    apply_project_globals(*r);
    s.looking_again = false;
    if (s.project_globals_open >= open) return false;
    ++s.globals_revision;
    return true;
}

void render_project_globals(renderer::ShaderGlobals values) {
    Store& s = store();
    if (values == s.project_globals) return;
    renderer::Renderer* r = bound();
    if (r != nullptr)
        for (const auto& [name, g] : s.project_globals)
            if (!values.contains(name) && !s.globals.contains(name) && !s.global_arrays.contains(name) && !s.global_textures.contains(name)) r->clear_global(name);
    s.project_globals = std::move(values);
    ++s.globals_revision;
    if (r != nullptr) apply_project_globals(*r);
}

std::uint64_t render_globals_revision() noexcept { return store().globals_revision; }

renderer::ShaderGlobals render_globals() {
    const Store& s = store();
    renderer::ShaderGlobals out = s.project_globals;
    for (const auto& [name, v] : s.globals) out.insert_or_assign(name, renderer::ShaderGlobal{renderer::ShaderGlobalKind::Vector, {v.x, v.y, v.z, v.w}, 0});
    for (const auto& [name, a] : s.global_arrays) out.insert_or_assign(name, renderer::ShaderGlobal{renderer::ShaderGlobalKind::Vectors, a, 0});
    for (const auto& [name, t] : s.global_textures) out.insert_or_assign(name, renderer::ShaderGlobal{renderer::ShaderGlobalKind::Texture, {}, t.id});
    return out;
}

std::array<std::uint32_t, 3> render_global_texture(std::uint64_t id, const rhi::Device& device) {
    renderer::Renderer* r = host().renderer;
    if (r == nullptr || host().device != &device) return {};
    const std::uint32_t index = r->texture_index(id);
    if (index == 0) return {};
    if (const renderer::RuntimeTexture* t = r->runtime_texture(id)) return {index, t->width(), t->height()};
    const auto size = r->render_texture_size(id);
    return {index, size[0], size[1]};
}

void render_apply_staged(renderer::Renderer& r) {
    Store& s = store();
    if (r.has_staged_draw_buffers() && !r.apply_staged_draw_buffers())
        core::emit(core::Severity::Error, "renderer", "draw buffer upload failed");
    if (s.globals_pending) {
        s.globals_pending = false;
        for (auto& [name, binding] : s.global_textures) {
            if (!binding.pending) continue;
            binding.pending = false;
            binding.resolved = apply_global_texture(r, name, binding.id);
        }
    }
    r.apply_staged_texture_draws();
}

void render_bind(renderer::Renderer* r, rhi::Device* device) {
    Store& s = store();
    if (r != nullptr) r->set_asset_binder([r](std::uint64_t id, renderer::Renderer::MissedAsset kind) { return render_rebind(*r, id, kind); });
    renderer::Renderer* old = host().renderer;
    if (old != nullptr && old != r) {
        if (s.globals_pending || old->has_staged_draw_buffers() || old->has_staged_texture_ops()) {
            gate();
            render_apply_staged(*old);
        }
        old->clear_texture_readbacks(false);
        for (const std::uint64_t id : s.asked_materials) old->unpin_asset(id);
        // the CPU store takes the objects back under their ids
        for (const auto& [id, declared] : s.render_textures) {
            const auto size = old->render_texture_size(id);
            LocalTexture& t = s.textures[id];
            t.render = true;
            t.render_format = old->render_texture_format(id);
            t.width = size[0] != 0 ? size[0] : declared[0];
            t.height = size[1] != 0 ? size[1] : declared[1];
            (void)old->render_texture_sampler(id, t.render_sampler);
        }
        s.render_textures.clear();
        for (std::uint64_t id : s.renderer_meshes) if (DynamicMesh* m = old->dynamic_mesh(id)) s.meshes[id] = {"script", *m};
        for (std::uint64_t id : s.renderer_textures) {
            if (old->is_drawn_runtime_texture(id)) (void)old->read_drawn_texture(id);
            if (RuntimeTexture* t = old->runtime_texture(id)) { LocalTexture& lt = s.textures[id]; lt.texture = *t; lt.mip_chain = old->texture_mip_chain(id); }
        }
        for (std::uint64_t id : s.renderer_materials) if (RuntimeMaterial* m = old->runtime_material(id)) s.materials.insert_or_assign(id, *m);
        for (std::uint64_t id : s.renderer_property_blocks) if (renderer::PropertyBlock* b = old->property_block(id)) s.property_blocks.insert_or_assign(id, *b);
        s.renderer_meshes.clear();
        s.renderer_textures.clear();
        s.renderer_materials.clear();
        s.renderer_property_blocks.clear();
    }
    if (old != r) { ++s.upload_binding; s.asked_materials.clear(); }
    host().renderer = r;
    host().device = device;
    s.warned = false;
    s.missing_materials.clear();
    s.missing_db = nullptr;
    s.missing_db_revision = 0;
    if (r == nullptr) return;
    for (auto it = s.meshes.begin(); it != s.meshes.end();) {
        if (r->adopt_mesh(it->first, it->second.first, std::move(it->second.second))) { s.renderer_meshes.insert(it->first); it = s.meshes.erase(it); }
        else ++it;
    }
    for (auto it = s.textures.begin(); it != s.textures.end();) {
        bool taken;
        if (it->second.render) { taken = r->bind_render_texture(it->first, it->second.width, it->second.height, it->second.render_format); if (taken) { (void)r->set_texture_sampler(it->first, it->second.render_sampler); s.render_textures[it->first] = {it->second.width, it->second.height}; } }
        else { taken = r->adopt_texture(it->first, std::move(it->second.texture), it->second.mip_chain); if (taken) s.renderer_textures.insert(it->first); }
        it = taken ? s.textures.erase(it) : std::next(it);
    }
    for (auto it = s.materials.begin(); it != s.materials.end();) {
        if (!r->adopt_material(it->first, it->second)) { ++it; continue; }
        if (const auto from = s.copy_sources.find(it->first); from != s.copy_sources.end()) r->record_copy_after(it->first, from->second);
        s.renderer_materials.insert(it->first);
        it = s.materials.erase(it);
    }
    // what code set on a material asset before there was a renderer
    for (auto& [id, read] : std::exchange(s.asset_materials, {})) {
        if (read.value.version() == read.original.version() || !give_material_values(*r, id, read.original)) continue;
        if (RuntimeMaterial* m = r->asset_material_editable(id)) *m = std::move(read.value);
    }
    for (auto it = s.property_blocks.begin(); it != s.property_blocks.end();) {
        if (r->adopt_property_block(it->first, std::move(it->second))) { s.renderer_property_blocks.insert(it->first); it = s.property_blocks.erase(it); }
        else ++it;
    }
    end_run_globals(*r);
    for (const auto& [name, v] : s.globals) { const float f[4] = {v.x, v.y, v.z, v.w}; r->set_global_vector(name, f); }
    for (const auto& [name, a] : s.global_arrays) r->set_global_vectors(name, a);
    for (auto& [name, binding] : s.global_textures) {
        binding.resolved = apply_global_texture(*r, name, binding.id);
        binding.pending = false;
    }
    s.globals_pending = false;
    for (const auto& [id, profile] : s.volume_profiles) { r->volumes().bind_profile(id, profile); r->own_asset(id, renderer::Renderer::AssetOwner::Caller); }
    for (const auto& [k, profile] : s.diffusion_profiles) r->materials().bind_diffusion_profile(k, profile, &r->textures());
    if (s.counter != 0) r->note_local_object(core::script_local_id(s.counter));
    for (const auto& [id, name] : s.object_names) r->set_object_name(id, name);
}

void render_settings(const renderer::RenderSettings& settings) { camera_settings() = settings; }
const renderer::RenderSettings& render_settings_bound() { return camera_settings(); }

void render_world_destroyed(ecs::World& world) {
    const auto lock = lock_services_waiting();
    Store& s = store();
    for (auto it = s.entity_property_blocks.begin(); it != s.entity_property_blocks.end();) {
        if (it->first.world == &world) {
            destroy_native_property_block(it->second.block_id);
            it = s.entity_property_blocks.erase(it);
        } else {
            ++it;
        }
    }
}

void render_finish_imports() {
    Store& s = store();
    std::erase_if(s.mesh_reads, [&](const auto& item) {
        auto& read = *item.second;
        if (!read.done.load(std::memory_order_acquire)) return false;
        if (read.mesh) s.asset_meshes.try_emplace(item.first, std::move(read.mesh));
        else s.failed_imports[item.first] = read.revision;
        return true;
    });
    std::erase_if(s.material_reads, [&](const auto& item) {
        const auto& read = *item.second;
        if (!read.done.load(std::memory_order_acquire)) return false;
        if (read.result) {
            RuntimeMaterial value(renderer::MaterialAsset::from_model_material(read.result->material, read.result->model_path));
            s.asset_materials.try_emplace(item.first, Store::ReadMaterial{value, value});
        } else s.failed_imports[item.first] = read.revision;
        return true;
    });
    if (!staged()) return;
    // An open drops the services lock. Keep only ids across a bind.
    std::vector<std::uint64_t> ready;
    for (const auto& [id, request] : s.rebinds) if (request.imports.ready()) ready.push_back(id);
    for (const auto id : ready) {
        if (!staged()) return;
        const auto request = s.rebinds.extract(id);
        if (request.empty()) continue;
        if (!request.mapped().imports.failure().empty()) {
            if (const auto* db = host().assets ? host().assets : s.db.get()) s.failed_imports[request.key()] = db->revision();
            continue;
        }
        auto& r = *bound();
        if (request.mapped().script) (void)bind_material_asset(r, request.key());
        else (void)render_rebind(r, request.key(), request.mapped().kind);
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>> finished;
    for (auto& [handle, group] : bind_groups()) {
        std::erase_if(group.imports, [&](const auto& item) {
            if (!item.second.ready()) return false;
            if (item.second.failure().empty()) {
                finished.emplace_back(handle, item.first);
                return false;
            }
            ++group.failed;
            return true;
        });
    }
    std::shared_ptr<scene::Project> project;
    std::string error;
    for (const auto& [handle, id] : finished) {
        auto* r = bound();
        if (!r) return;
        const bool present = r->own_bound_for_scenes(id) && r->asset_bound_now(id);
        if (!present && !project) project = run_project(error);
        if (staged() != r) return;
        const auto group = bind_groups().find(handle);
        if (group == bind_groups().end()) continue;
        const auto item = group->second.imports.extract(id);
        if (!item.empty() && !present && (!project || !bind_asset_now(*r, id, *project))) ++group->second.failed;
    }
}

void render_prune_property_blocks() { prune_dead_property_blocks(); }
void render_give_back_models() { if (Store& s = store(); !s.kept_models.empty()) (void)s.kept_models.take_all(); }

void render_clear_missing_materials() {
    Store& s = store();
    s.mesh_reads.clear();
    s.failed_imports.clear();
    s.material_reads.clear();
    s.rebinds.clear();
    s.asset_meshes.clear();
    s.shader_warnings.clear();
    s.missing_materials.clear();
    s.missing_db = nullptr;
    s.missing_db_revision = 0;
}

std::uint64_t render_material_bind_attempts() noexcept { return store().material_bind_attempts; }
RenderBindingStats render_binding_stats() noexcept { return store().stats; }

// Every object of the store in use, the renderer's and the managed tables of them.
void release_objects() {
    renderer::Renderer::restore_all_asset_materials();
    // the next run numbers its objects from 1 again, so none of this run's may stay in the renderer or the runtime's tables
    if (renderer::Renderer* r = bound(); r != nullptr) {
        r->clear_texture_readbacks(false);
        for (const auto& [id, preload] : store().sprite_preloads) if (preload.pinned) r->release_preloaded_sprites(preload.ids);
        for (const std::uint64_t id : store().asked_materials) r->unpin_asset(id);
        for (const auto& [id, info] : store().runtime_sprites) r->destroy_sprite(id);
        r->release_script_objects();
        r->sync_runtime_assets();
    }
    (void)scripting::managed_control(JAGE_CONTROL_RENDER_RESET);
    Store& s = store();
    for (const auto& [k, rec] : s.entity_property_blocks) destroy_native_property_block(rec.block_id);
    s.entity_property_blocks.clear();
    s.meshes.clear();
    s.textures.clear();
    s.asset_textures.clear();
    s.materials.clear();
    s.property_blocks.clear();
    s.render_textures.clear();
    s.declared_render_textures.clear();
    s.declared_rt_stamp = {};
    s.renderer_meshes.clear();
    s.renderer_textures.clear();
    s.renderer_materials.clear();
    s.instanced.clear();
    s.renderer_property_blocks.clear();
    s.globals.clear();
    s.global_arrays.clear();
    s.local_readbacks.clear();
    s.global_textures.clear();
    s.globals_pending = false;
    s.asset_meshes.clear();
    s.mesh_reads.clear();
    s.failed_imports.clear();
    s.material_reads.clear();
    s.rebinds.clear();
    (void)s.kept_models.take_all();
    s.volume_profiles.clear();
    s.diffusion_profiles.clear();
    s.asset_materials.clear();
    s.copy_sources.clear();
    s.asset_material_guids.emplace();
    s.missing_materials.clear();
    s.missing_textures.clear();
        s.refused_textures.clear();
    s.missing_db = nullptr;
    s.missing_db_revision = 0;
    s.draw_materials.clear();
    s.asked_materials.clear();
    s.runtime_sprites.clear();
    s.sprite_preloads.clear();
    s.counter = 0;
    s.foreign_local_warned.clear();
    s.object_names.clear();
    s.db.reset();
    s.db_folder.clear();
    s.png.clear();
    s.png_id = 0;
}

void render_reset() {
    Store& s = store();
    s.shader_warnings.clear();
    for (const auto& [name, v] : s.globals) s.globals_to_end.insert(name);
    for (const auto& [name, v] : s.global_arrays) s.globals_to_end.insert(name);
    for (const auto& [name, v] : s.global_textures) s.globals_to_end.insert(name);
    release_objects();
    drop_waiting_prefabs();
    {
        ScreenCaptureChannel& ch = screen_capture_channel();
        std::vector<ScreenCaptureCallback> cancelled;
        {
            const std::lock_guard lock(ch.mutex);
            for (auto& [id, e] : ch.entries) if (e.callback) cancelled.push_back(std::move(e.callback));
            ch.pending.clear();
            ch.in_flight_batches.clear();
            ch.entries.clear();
        }
        for (auto& cb : cancelled) cb(0, 0, {});
    }
    // the renderer outlives the run in the editor's Game view: the next run starts on the project's values
    if (!s.globals_to_end.empty()) ++s.globals_revision;
    if (renderer::Renderer* r = s.globals_to_end.empty() ? nullptr : bound(); r != nullptr) end_run_globals(*r);
}

void edit_stage_begin(renderer::Renderer& r, rhi::Device& device, std::uint32_t owner) {
    EditStage& e = edit_stage();
    e.owner = owner;
    if (e.on) return;
    Host& h = host();
    e.host_renderer = std::exchange(h.renderer, &r);
    e.host_device = std::exchange(h.device, &device);
    e.host_gate = std::exchange(h.gate, nullptr);
    e.renderer = &r;
    e.on = true;
}

void edit_stage_end() {
    EditStage& e = edit_stage();
    if (!e.on) return;
    if (e.renderer != nullptr) render_apply_staged(*e.renderer);
    Host& h = host();
    h.renderer = e.host_renderer;
    h.device = e.host_device;
    h.gate = e.host_gate;
    e.owner = 0;
    e.on = false;
}

std::size_t edit_stage_objects(std::uint32_t owner) {
    const EditStage& e = edit_stage();
    const auto it = e.made.find(owner);
    if (it == e.made.end() || e.renderer == nullptr) return 0;
    std::size_t n = 0;
    for (const std::uint64_t id : it->second)
        if (e.renderer->draw_buffer_size(id)[0] != 0 || e.renderer->dynamic_mesh(id) != nullptr || e.renderer->runtime_texture(id) != nullptr || e.renderer->render_texture_size(id)[0] != 0 || e.renderer->runtime_material(id) != nullptr) ++n;
    return n;
}

void edit_stage_release() {
    EditStage& e = edit_stage();
    if (e.renderer == nullptr) return;
    edit_stage_begin(*e.renderer, e.renderer->device(), 0);
    for (const auto& [name, v] : e.store.globals) e.renderer->clear_global(name);
    for (const auto& [name, v] : e.store.global_arrays) e.renderer->clear_global(name);
    for (const auto& [name, v] : e.store.global_textures) e.renderer->clear_global(name);
    for (const auto& [owner, ids] : e.made) for (const std::uint64_t id : ids) if (e.renderer->draw_buffer_size(id)[0] != 0) (void)e.renderer->destroy_draw_buffer(id);
    release_objects();
    e.made.clear();
    edit_stage_end();
    e.renderer = nullptr;
    ++e.releases;
}
std::uint64_t edit_stage_releases() noexcept { return edit_stage().releases; }

// The stage's values once more over a renderer that took the project's.
void edit_stage_globals() {
    EditStage& e = edit_stage();
    if (!e.on || e.renderer == nullptr) return;
    for (const auto& [name, v] : e.store.globals) { const float f[4] = {v.x, v.y, v.z, v.w}; e.renderer->set_global_vector(name, f); }
    for (const auto& [name, a] : e.store.global_arrays) e.renderer->set_global_vectors(name, a);
    for (auto& [name, binding] : e.store.global_textures) binding.resolved = apply_global_texture(*e.renderer, name, binding.id);
}

void fill_render(JageApi& t) {
    t.sprite_info = serialized<&sprite_info>();
    t.sprite_create = serialized<&sprite_create>();
    t.sprite_destroy = serialized<&sprite_destroy>();
    t.sorting_layer_count = serialized<&sorting_layer_count>();
    t.sorting_layer_at = serialized<&sorting_layer_at>();
    t.sorting_layer_rank = serialized<&sorting_layer_rank>();
    t.sprites_preload = serialized<&sprites_preload>();
    t.sprites_preload_state = serialized<&sprites_preload_state>();
    t.sprites_preload_release = serialized<&sprites_preload_release>();
    t.vegetation_set_cells = serialized<&vegetation_set_cells>();
    t.vegetation_get_cells = serialized<&vegetation_get_cells>();
    t.vegetation_stats = serialized<&vegetation_stats>();
    t.vegetation_plant_levels = serialized<&vegetation_plant_levels>();
    t.mesh_create = serialized<&mesh_create>();
    t.mesh_destroy = serialized<&mesh_destroy>();
    t.mesh_set = serialized<&mesh_set>();
    t.mesh_get = serialized<&mesh_get>();
    t.mesh_get_snapshot = serialized<&mesh_get_snapshot>();
    t.mesh_info = serialized<&mesh_info>();
    t.mesh_configure = serialized<&mesh_configure>();
    t.mesh_recalculate = serialized<&mesh_recalculate>();
    t.mesh_clear = serialized<&mesh_clear>();
    t.mesh_set_lod_count = serialized<&mesh_set_lod_count>();
    t.mesh_set_lods = serialized<&mesh_set_lods>();
    t.mesh_lods = serialized<&mesh_lods>();
    t.mesh_lods_snapshot = serialized<&mesh_lods_snapshot>();
    t.mesh_set_lod_curve = serialized<&mesh_set_lod_curve>();
    t.mesh_set_vertex_stream = serialized<&mesh_set_vertex_stream>();
    t.mesh_release = serialized<&mesh_release>();
    t.mesh_submesh = serialized<&mesh_submesh>();
    t.voxel_mesh = &voxel_mesh;  // takes the services' lock itself, around the look-ups and the upload only
    t.draw_mesh = serialized<&draw_mesh>();
    t.draw_mesh_indirect = serialized<&draw_mesh_indirect>();
    t.draw_buffer_create = serialized<&draw_buffer_create>();
    t.draw_buffer_set = serialized<&draw_buffer_set>();
    t.draw_buffer_destroy = serialized<&draw_buffer_destroy>();
    t.texture_create = serialized<&texture_create>();
    t.render_texture_create = serialized<&render_texture_create>();
    t.render_texture_create_format = serialized<&render_texture_create_format>();
    t.texture_info_gpu_format = serialized<&texture_info_gpu_format>();
    t.texture_destroy = serialized<&texture_destroy>();
    t.texture_info = serialized<&texture_info>();
    t.texture_set_sampler = serialized<&texture_set_sampler>();
    t.texture_pixels = serialized<&texture_pixels>();
    t.texture_resize = serialized<&texture_resize>();
    t.texture_apply = serialized<&texture_apply>();
    t.texture_apply_block = serialized<&texture_apply_block>();
    t.texture_upload_done = serialized<&texture_upload_done>();
    t.texture_load_image = serialized<&texture_load_image>();
    t.texture_encode_png = &texture_encode_png;  // takes the services' lock itself, around its snapshot and cache only
    t.texture_encode_file_snapshot = &texture_encode_file_snapshot;
    t.texture_encode_png_snapshot = &texture_encode_png_snapshot;  // as texture_encode_png
    t.texture_read_render = serialized<&texture_read_render>();
    t.camera_render = serialized<&camera_render>();
    t.reflection_probe_render = serialized<&reflection_probe_render>();
    t.reflection_probe_status = serialized<&reflection_probe_status>();
    t.camera_math = serialized<&camera_math>();
    t.camera_main = serialized<&camera_main>();
    t.renderer_bounds = serialized<&renderer_bounds>();
    t.material_create = serialized<&material_create>();
    t.material_asset_bind = serialized<&material_asset_bind>();
    t.material_destroy = serialized<&material_destroy>();
    t.material_set = serialized<&material_set>();
    t.material_get = serialized<&material_get>();
    t.material_set_texture = serialized<&material_set_texture>();
    t.material_keyword = serialized<&material_keyword>();
    t.material_set_queue = serialized<&material_set_queue>();
    t.material_instance = serialized<&material_instance>();
    t.particles_emit = serialized<&particles_emit>();
    t.graph_property = serialized<&graph_property>();
    t.graph_event = serialized<&graph_event>();
    t.graph_alive = serialized<&graph_alive>();
    t.terrain_contact = serialized<&terrain_contact>();
    t.terrain_layer_mask = serialized<&terrain_layer_mask>();
    t.terrain_layer_depth = serialized<&terrain_layer_depth>();
    t.terrain_relief = serialized<&terrain_relief>();
    t.material_programs = serialized<&material_programs>();
    t.programs_in_making = serialized<&programs_in_making>();
    t.render_refresh_lighting = serialized<&render_refresh_lighting>();
    t.particles_control = serialized<&particles_control>();
    t.particles_state = serialized<&particles_state>();
    t.particles_stop = serialized<&particles_stop>();
    t.render_set_global = serialized<&set_global>();
    t.render_set_global_vectors = serialized<&set_global_vectors>();
    t.render_set_global_texture = serialized<&set_global_texture>();
    t.camera_rendered = serialized<&camera_rendered>();
    t.render_stats = serialized<&render_stats>();
    t.shader_find = serialized<&shader_find>();
    t.material_shader = serialized<&material_shader>();
    t.material_is_skybox = serialized<&material_is_skybox>();
    t.shader_error = serialized<&shader_error>();
    t.volume_profile_bind = serialized<&volume_profile_bind>();
    t.material_set_string = serialized<&material_set_string>();
    t.material_get_string = serialized<&material_get_string>();
    t.diffusion_profile_bind = serialized<&diffusion_profile_bind>();
    t.renderer_property_block_begin = serialized<&renderer_property_block_begin>();
    t.renderer_property_block_set = serialized<&renderer_property_block_set>();
    t.renderer_lod_choice = serialized<&renderer_lod_choice>();
    t.renderer_property_block_snapshot = serialized<&renderer_property_block_snapshot>();
    t.texture_blit = serialized<&texture_blit>();
    t.texture_draw = serialized<&texture_draw>();
    t.texture_blit_material = serialized<&texture_blit_material>();
    t.texture_draw_mesh = serialized<&texture_draw_mesh>();
    t.texture_readback = serialized<&texture_readback>();
    t.texture_readback_request = serialized<&texture_readback_request>();
    t.texture_readback_poll = serialized<&texture_readback_poll>();
    t.texture_encode_jpg_snapshot = &texture_encode_jpg_snapshot;  // takes the services' lock itself, around its snapshot only
    t.screen_capture_request = serialized<&screen_capture_request>();
    t.screen_capture_poll = serialized<&screen_capture_poll>();
    t.material_get_queue = serialized<&material_get_queue>();
    t.entity_visual_ready = serialized<&entity_visual_ready>();
    t.assets_bind = serialized<&assets_bind>();
    t.assets_bind_state = serialized<&assets_bind_state>();
    t.load_ready = serialized<&load_ready>();
    t.assets_bind_release = serialized<&assets_bind_release>();
    t.asset_bound = serialized<&asset_bound>();
    t.render_texture_resize = serialized<&render_texture_resize>();
    t.render_texture_release = serialized<&render_texture_release>();
    t.render_set_object_name = serialized<&render_set_object_name>();
    t.screen_capture_poll_bytes_snapshot = serialized<&screen_capture_poll_bytes_snapshot>();
}

void hold_prefab_for_streamer(std::uint64_t group, std::string name, scene::Document document) {
    waiting_prefabs().push_back({group, std::move(name), std::move(document)});
}

void drop_waiting_prefabs() {
    if (renderer::Renderer* r = host().renderer) for (const WaitingPrefab& p : waiting_prefabs()) r->release_entity_group(p.group);
    waiting_prefabs().clear();
}

// What code asked for before the streamer was there goes to it, under the services lock.
void hand_waiting_binds(renderer::StreamedAssets& streamer) {
    const bool groups = std::any_of(bind_groups().begin(), bind_groups().end(), [](const auto& g) { return g.second.waits; });
    if (!groups && waiting_prefabs().empty()) return;
    gate();
    for (auto& [handle, g] : bind_groups()) if (std::exchange(g.waits, false)) streamer.bind_ahead(handle, g.ids);
    for (const WaitingPrefab& p : std::exchange(waiting_prefabs(), {}))
        if (renderer::Renderer* r = host().renderer; !streamer.want_prefab_document(p.group, p.name, p.document) && r != nullptr) r->release_entity_group(p.group);
}

void release_bind_groups_locked() {
    if (!store().asked_materials.empty()) {
        if (renderer::Renderer* r = bound()) for (const std::uint64_t id : store().asked_materials) r->unpin_asset(id);
        store().asked_materials.clear();
    }
    std::vector<std::uint64_t> open;
    for (const auto& [handle, g] : bind_groups()) open.push_back(handle);
    for (const std::uint64_t handle : open) assets_bind_release(handle);
}

void release_bind_groups() {
    const std::lock_guard lock(services_mutex());
    release_bind_groups_locked();
}

}  // namespace jage::scripting::bindings::detail

namespace jage::scripting::bindings {

void set_frame_capture_available(bool available) noexcept {
    detail::ScreenCaptureChannel& ch = detail::screen_capture_channel();
    std::vector<ScreenCaptureCallback> cancelled;
    {
        const std::lock_guard lock(ch.mutex);
        ch.available = available;
        if (!available) {
            for (auto it = ch.entries.begin(); it != ch.entries.end();) {
                if (it->second.state == 0) {
                    if (it->second.callback) {
                        cancelled.push_back(std::move(it->second.callback));
                        it = ch.entries.erase(it);
                        continue;
                    }
                    it->second.state = -1;
                }
                ++it;
            }
            ch.pending.clear();
            ch.in_flight_batches.clear();
        }
    }
    for (auto& cb : cancelled) cb(0, 0, {});
}

bool screen_capture_requested() noexcept {
    detail::ScreenCaptureChannel& ch = detail::screen_capture_channel();
    const std::lock_guard lock(ch.mutex);
    return !ch.pending.empty();
}

std::uint64_t request_screen_capture_async(ScreenCaptureCallback on_complete) {
    detail::ScreenCaptureChannel& ch = detail::screen_capture_channel();
    const std::lock_guard lock(ch.mutex);
    if (!ch.available) {
        core::emit(core::Severity::Error, "script-render", "screen capture needs a host with a presented frame (not available on server or headless profiles)");
        return 0;
    }
    if (ch.pending.size() >= kMaxDeferredScreenCaptures) {
        core::emit(core::Severity::Warning, "script-render",
            "screen capture deferred queue full (" + std::to_string(kMaxDeferredScreenCaptures) + " pending): request refused");
        return 0;
    }
    const std::uint64_t id = ++ch.next_id;
    detail::ScreenCaptureEntry entry;
    entry.callback = std::move(on_complete);
    ch.entries.emplace(id, std::move(entry));
    ch.pending.push_back(id);
    return id;
}

std::uint64_t take_screen_capture_batch() noexcept {
    detail::ScreenCaptureChannel& ch = detail::screen_capture_channel();
    const std::lock_guard lock(ch.mutex);
    if (ch.pending.empty()) return 0;
    const std::uint64_t batch = ++ch.next_batch;
    ch.in_flight_batches.emplace(batch, std::move(ch.pending));
    ch.pending.clear();
    return batch;
}

bool take_screen_capture_request() noexcept { return take_screen_capture_batch() != 0; }

void deliver_screen_capture(std::uint64_t batch, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> rgba) {
    detail::ScreenCaptureChannel& ch = detail::screen_capture_channel();
    const bool valid = width > 0 && height > 0 && rgba.size() == static_cast<std::size_t>(width) * height * 4;
    struct PendingCall { ScreenCaptureCallback cb; std::vector<std::uint8_t> pixels; };
    std::vector<PendingCall> calls;
    {
        const std::lock_guard lock(ch.mutex);
        auto bit = batch != 0 ? ch.in_flight_batches.find(batch) : ch.in_flight_batches.begin();
        if (bit == ch.in_flight_batches.end()) return;
        std::vector<std::uint64_t> ids = std::move(bit->second);
        ch.in_flight_batches.erase(bit);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto it = ch.entries.find(ids[i]);
            if (it == ch.entries.end()) continue;
            const bool last = i + 1 == ids.size();
            if (it->second.callback) {
                ScreenCaptureCallback cb = std::move(it->second.callback);
                ch.entries.erase(it);
                calls.push_back(PendingCall{std::move(cb), valid ? (last ? std::move(rgba) : rgba) : std::vector<std::uint8_t>{}});
                continue;
            }
            if (!valid) { it->second.state = -1; continue; }
            it->second.width = width;
            it->second.height = height;
            it->second.rgba = last ? std::move(rgba) : rgba;
            it->second.state = 1;
        }
    }
    for (PendingCall& c : calls) c.cb(valid ? width : 0u, valid ? height : 0u, std::move(c.pixels));
}

void deliver_screen_capture(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> rgba) {
    deliver_screen_capture(0, width, height, std::move(rgba));
}

}  // namespace jage::scripting::bindings
