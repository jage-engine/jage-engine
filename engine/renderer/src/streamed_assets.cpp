// source: own, manual 15 "Streamed chunk assets"

// Streamed chunk assets and async prefab binds: read on jage-stream-assets, finished by loader threads, handed over by a frame (manual 15).
#include "jage/renderer/streamed_assets.hpp"
#include "jage/streaming/index.hpp"
#include "jage/renderer/cloth.hpp"
#include "jage/renderer/sprite_assets.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/assets/hlod.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/read_marks.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/impostors_beside.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "project_diffusion.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shaders/compiler.hpp"

#include "material_slots.hpp"
#include "loader_threads.hpp"
#include "made_texture.hpp"
#include "texture_reads.hpp"
#include "load_heads.hpp"
#include "jage/renderer/load_room.hpp"

namespace jage::renderer {

struct StreamedAssets::SceneBind {
    std::weak_ptr<const int> owner;
    std::atomic<std::size_t> pending{0};
    std::atomic<std::uint64_t> missing{0};
    AwaitedDocumentEnd end;
    std::vector<std::uint64_t> draws, skins;
    bool took_end = false, document_pending = false;
    std::shared_ptr<const LoadGroups> groups;
    std::shared_ptr<const LoadSet> set;
    std::vector<std::uint64_t> ids;
};

namespace {

constinit std::atomic<std::uint64_t> g_prepared_bytes{0};
JAGE_MEMORY_POOL("assets-prepared", "renderer", "assets read and decoded, waiting for their upload", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return g_prepared_bytes.load(std::memory_order_relaxed); });
std::atomic<bool> g_hold_prefab_commits{false};
std::atomic<bool> g_hold_reads{false};
std::atomic<std::int64_t> g_hold_reads_until_ns{0}, g_hold_reads_for_ns{0}, g_hold_index_ns{0};
std::atomic<std::uint64_t> g_index_opens_held{0};
std::atomic<std::uint64_t> g_kept_model_bytes{0};  // a test's bound
std::atomic<std::uint32_t> g_index_opens_wait{0};
std::atomic<bool> g_hold_index_ending{false}, g_hold_index_first{false};
std::atomic<std::int64_t> g_slow_derivation_ns{0}, g_stall_derivation_ns{0};
std::mutex g_slow_derivation;
std::atomic<void (*)(std::uint64_t, std::string_view)> g_foreign_reader{nullptr};
std::atomic<void (*)(std::uint64_t, const std::vector<std::string>&)> g_skin_reader{nullptr};

// One derivation into the cache: counted while it runs; the faults stretch it one at a time, working in 50 ms steps or stalled.
struct DerivationScope {
    std::atomic<std::uint32_t>& running;
    std::atomic<std::uint64_t>& ended;
    DerivationScope(std::atomic<std::uint32_t>& r, std::atomic<std::uint64_t>& started, std::atomic<std::uint64_t>& e) : running(r), ended(e) {
        running.fetch_add(1, std::memory_order_relaxed);
        const std::int64_t slow = g_slow_derivation_ns.load(std::memory_order_relaxed), stall = g_stall_derivation_ns.load(std::memory_order_relaxed);
        if (slow <= 0 && stall <= 0) { started.fetch_add(1, std::memory_order_relaxed); return; }
        const std::lock_guard lock(g_slow_derivation);
        started.fetch_add(1, std::memory_order_relaxed);
        for (std::int64_t left = slow; left > 0; left -= 50'000'000) {
            platform::sleep_ns(std::min<std::int64_t>(left, 50'000'000));
            assets::note_derivation_work();
        }
        if (stall > 0) platform::sleep_ns(stall);
    }
    ~DerivationScope() {
        ended.fetch_add(1, std::memory_order_relaxed);
        running.fetch_sub(1, std::memory_order_relaxed);
    }
    DerivationScope(const DerivationScope&) = delete;
    DerivationScope& operator=(const DerivationScope&) = delete;
};

// Environment: a volume profile with its pictures, or a picture that probes, lamps or a caller's texture name by its id
enum class Kind : std::uint8_t { Unknown, Mesh, Material, DefaultMaterial, GraphMaterial, Skybox, ExtraDoc, Foreign, Sprite, Environment };
enum class Stage : std::uint8_t { Queued, Reading, Decoding, Synchronous, Bound, Failed };

// A mesh's primitive as a loader thread made it; one nobody took over goes back, on whatever thread.
struct LoadedPart {
    explicit LoadedPart(Renderer& r) : renderer(&r) {}
    ~LoadedPart() { give_up(); }
    LoadedPart(LoadedPart&& o) noexcept : renderer(o.renderer), mesh(std::exchange(o.mesh, {})), skin(std::exchange(o.skin, {})) {}
    LoadedPart(const LoadedPart&) = delete;
    LoadedPart& operator=(const LoadedPart&) = delete;
    LoadedPart& operator=(LoadedPart&&) = delete;
    void give_up() {
        if (mesh.valid()) renderer->meshes().give_up(std::move(mesh));
        if (skin.valid()) renderer->give_up_skin(std::move(skin));
    }
    [[nodiscard]] bool ended() const noexcept { return mesh.ticket.ended() && skin.ticket.ended(); }
    [[nodiscard]] bool good() const noexcept { return mesh.valid() && !skin.failed && mesh.ticket.state() == UploadState::Done && skin.ticket.state() == UploadState::Done; }

    Renderer* renderer;
    LoadedMesh mesh;
    Renderer::LoadedSkin skin;
};

struct PreparedTerrainArray {
    std::string kind;  // "splat", "normal", "mask", "control", "holes"
    std::vector<assets::TextureBlob> blobs;
    std::vector<TerrainSlicePlan> slice_plans;
    bool pack_error = false;
    std::string pack_error_text;
    std::uint64_t cpu_bytes = 0;
    MadeTexture made;  // instead of blobs, where a loader thread made it
};

struct PreparedSkyboxTex {
    std::string prop, key, orig_ref;
    assets::SamplerSettings sampler;
    bool has_sampler = false;
    assets::CubeMapping cube = assets::CubeMapping::None;
    bool has_explicit_srgb = false, explicit_srgb = false;
    std::vector<std::uint8_t> raw_bytes;
    assets::Image image;
    std::array<assets::Image, 6> faces;
    bool is_cube = false, ok = false;
    bool gone = false;  // the index names no such file
    std::uint64_t cpu_bytes = 0;
    MadeTexture made;  // instead of image or faces, where a loader thread made it
};

struct PreparedVolume {
    std::uint64_t profile_id = 0;
    VolumeProfile profile;
    struct Tex {
        std::string key, path;
        bool srgb = false, lut = false;
        std::vector<std::uint8_t> raw;
        assets::Image img;
        bool ok = false;
        bool gone = false;  // the index names no such file
        std::uint64_t cpu_bytes = 0;
        MadeTexture made;  // instead of the image's texels, where a loader thread made it; so below
    };
    std::vector<Tex> textures;
};

struct PreparedProbe {
    std::uint64_t asset_id = 0;
    bool is_cubemap = false;
    std::string path;
    assets::CubeMapping cube = assets::CubeMapping::None;
    std::vector<std::uint8_t> raw;
    assets::Image img;
    std::array<assets::Image, 6> faces;
    bool ok = false;
    std::uint64_t cpu_bytes = 0;
    MadeTexture made;
};

// A spot light's cookie: its file read, then its mip chain decoded off the frame.
struct PreparedLightCookie {
    std::uint64_t asset_id = 0;
    std::string path;
    std::vector<std::uint8_t> raw;
    std::vector<assets::Image> mips;
    std::uint64_t cpu_bytes = 0;
    MadeTexture made;
};

// A local light's IES profile: its file read, then parsed off the frame.
struct PreparedLightProfile {
    std::uint64_t asset_id = 0;
    std::string path;
    std::vector<std::uint8_t> raw;
    assets::LightProfile profile;
    bool parsed = false;
    MadeTexture made;
};

struct MadeImpostor {
    std::array<MadeTexture, Renderer::kImpostorArrays> arrays;
    std::uint64_t cpu_bytes = 0;
};

// A sprite's page as the reader read it, for every entry wanted meanwhile; one loader thread makes its texture.
struct SpritePage {
    PreparedSpritePage page;
    OneLoad load;
    MadeTexture made;
    bool has_texels = true, skipped = false;
};

struct PreparedRenderTarget {
    std::uint64_t id = 0;
    std::uint32_t w = 0, h = 0;
    std::string path, ref;
    TextureFormat format = TextureFormat::RGBAFloat;
};

struct PreparedShapeMesh {
    std::uint64_t id = 0;
    assets::MeshPrimitive prim;
};

// The textures a document sink's asset names, bound by their ids and owned by it; without an owner they stay.
struct SinkTextures {
    struct Named {
        std::uint64_t id = 0;
        std::string reference;
        bool flat = true;  // false: a 3D or cube texture, stored as its file is
    };
    std::uint64_t owner_asset = 0;
    std::vector<Named> textures;
};

// What a document names, once the renderer holds it: a later reading of a document passes it by while what it was read from stands.
enum class HeldKind : std::uint8_t { Target, Cloth, Volume, Probe, Cookie, LightProfile, Shape, Impostor, FarField, Texture };
using HeldItem = std::pair<HeldKind, std::uint64_t>;
struct HeldFrom {
    std::string how;          // what decides it beside its files: its path, its import, its settings
    assets::ReadMarks files;
    std::string store_key;    // of a texture and a far-field set
    bool flat = true;         // SinkTextures::Named::flat
};

bool collect_draws(const scene::Document& expanded, const auto& add_mesh, const auto& add_mat, bool sprites) {
    bool has_extra = !expanded.singletons().empty();
    auto ref_of = [](const core::json::Value& c, const char* field) -> std::string {
        const core::json::Value* r = c.find(field);
        return r != nullptr && r->type() == core::json::Type::String ? r->as_string() : std::string();
    };
    for (const scene::LocalId lid : expanded.all()) {
        const scene::Entity* e = expanded.find(lid);
        if (e == nullptr) continue;
        if (sprites) for (const char* type : {"SpriteRenderer", "SpriteMask", "TileRule2D"}) {
            if (const auto it = e->components.find(type); it != e->components.end()) {
                add_mat(ref_of(it->second, "sprite"));
                add_mat(ref_of(it->second, "material"));
            }
        }
        if (sprites) if (const auto tlit = e->components.find("TileLayer2D"); tlit != e->components.end() && !ref_of(tlit->second, "tile_set").empty()) has_extra = true;
        if (e->components.contains("Camera")) {
            if (const auto cit = e->components.find("Camera"); !ref_of(cit->second, "target_texture").empty()) has_extra = true;
        }
        if (const auto eit = e->components.find("Environment"); eit != e->components.end()) {
            add_mat(ref_of(eit->second, "skybox"));
            add_mat(ref_of(eit->second, "custom_reflection"));
        }
        if (e->components.contains("Cloth") || e->components.contains("Volume") || e->components.contains("EnvironmentRegion") || e->components.contains("ReflectionProbe") || e->components.contains("Impostor") || e->components.contains("ParticleShape")) {
            has_extra = true;
        }
        if (const auto lit = e->components.find("Light"); lit != e->components.end() && (!ref_of(lit->second, "cookie").empty() || !ref_of(lit->second, "profile").empty())) has_extra = true;
        for (const char* kind : {"DecalProjector", "ParticleCollisionDecal", "GroundPatch"}) if (const auto dit = e->components.find(kind); dit != e->components.end()) add_mat(ref_of(dit->second, "material"));
        if (const auto pit = e->components.find("ParticleRenderer"); pit != e->components.end()) {
            add_mat(ref_of(pit->second, "material"));
            add_mat(ref_of(pit->second, "trail_material"));
            if (ref_of(pit->second, "render_mode") == "Mesh") add_mesh(ref_of(pit->second, "mesh"), false);
        }
        if (const auto tit = e->components.find("TrailRenderer"); tit != e->components.end()) add_mat(ref_of(tit->second, "material"));
        if (const auto cit = e->components.find("CsgCombine"); cit != e->components.end()) {
            if (const core::json::Value* list = cit->second.find("materials"); list != nullptr && list->type() == core::json::Type::Array)
                for (const core::json::Value& mv : list->as_array()) if (mv.type() == core::json::Type::String) add_mat(mv.as_string());
        }
        if (const auto bit = e->components.find("CsgBody"); bit != e->components.end()) {
            add_mat(ref_of(bit->second, "material"));
            add_mat(ref_of(bit->second, "interior_material"));
            if (const core::json::Value* src = bit->second.find("source"); src != nullptr && src->type() == core::json::Type::Object)
                if (ref_of(*src, "kind") == "Mesh" && !ref_of(*src, "mesh").empty()) has_extra = true;
        }
        if (const auto mit = e->components.find("MeshRenderer"); mit != e->components.end()) {
            const bool skinned = e->components.contains("SkinnedMesh");
            add_mesh(ref_of(mit->second, "mesh"), skinned);
            add_mat(ref_of(mit->second, "material"));
            if (const core::json::Value* list = mit->second.find("materials"); list != nullptr && list->type() == core::json::Type::Array) {
                for (const core::json::Value& mv : list->as_array()) if (mv.type() == core::json::Type::String) add_mat(mv.as_string());
            }
        }
    }
    if (const auto sit = expanded.singletons().find("Environment"); sit != expanded.singletons().end()) {
        add_mat(ref_of(sit->second, "skybox"));
        add_mat(ref_of(sit->second, "custom_reflection"));
    }
    return has_extra;
}


void scene_draws(const scene::Document& doc, std::vector<std::uint64_t>& ids, std::vector<std::uint64_t>& skins) {
    std::unordered_set<std::uint64_t> seen(ids.begin(), ids.end());
    const auto add = [&](const std::string& key, bool skin = false) {
        const auto id = static_cast<std::uint64_t>(std::strtoull(key.c_str(), nullptr, 16));
        if (id == 0 || core::is_script_local_id(id)) return;
        if (seen.insert(id).second) ids.push_back(id);
        if (skin) skins.push_back(id);
    };
    (void)collect_draws(doc, add, add, true);
    std::sort(skins.begin(), skins.end());
}

// What an entry reads of its document: all of it for a prefab, one of the two parts of an awaited one.
enum class DocumentPart : std::uint8_t { Whole, First, Rest };

struct PreparedExtraDoc {
    std::shared_ptr<const scene::Document> doc;
    DocumentPart part = DocumentPart::Whole;
    std::shared_ptr<const AwaitedDocument> asked;       // for a part
    std::vector<std::shared_ptr<const void>> expected;  // what its sinks bound, held until the renderer took the end
    std::vector<std::uint64_t> named;                   // the assets its sinks' documents name
    std::vector<std::uint64_t> draws, skins;
    bool lacking = false;                               // something it names did not load
    std::vector<std::pair<HeldItem, HeldFrom>> brought;  // read here
    std::vector<HeldItem> passed;                        // held already
    std::vector<SinkTextures> sink_textures;
    std::vector<assets::HlodProxy> far_field;
    std::vector<PreparedVolume> volumes;
    std::vector<PreparedCloth> cloth;
    std::vector<PreparedProbe> probes;
    std::vector<PreparedLightCookie> light_cookies;
    std::vector<PreparedLightProfile> light_profiles;
    std::vector<PreparedRenderTarget> render_targets;
    std::vector<PreparedShapeMesh> shape_meshes;
    std::vector<ProjectImpostor> impostors;
    std::vector<MadeImpostor> made_impostors;  // of each impostor
    std::vector<LoadedPart> made_far_field;    // of each proxy, where a loader thread made the set
    std::size_t next_vol = 0, next_probe = 0, next_light_cookie = 0, next_light_profile = 0, next_impostor = 0;
    bool targets_done = false, shapes_done = false, far_field_done = false, far_field_failed = false;
};

struct Texture {
    std::string key, property;
    std::string path;                 // the project file it comes from, a model's for a picture inside one
    MaterialTextureSpec spec;
    MaterialTextureImport import;
    bool has_import = false;
    bool gone = false;                // the index names no such file
    shadergraph::PropertyType graph_slot_type = shadergraph::PropertyType::Texture2D;
    std::shared_ptr<TextureRead> read;  // none where the store holds its texels under `store_key`
    bool first = false;               // it asked for the read first
    std::string store_key;
};

struct Entry {
    std::uint64_t id = 0;
    std::string key;                  // the 16 hex digits a document names it by, the store key
    Kind kind = Kind::Unknown;       // the reader's until its read ends
    bool holds_document = false;     // of kind ExtraDoc, settled where it is made: what another thread may ask during the read
    std::uint64_t reservation = 0;
    LoaderThreads::Coming coming;     // its read, for the chunks that want it: under the mutex while it is queued, then the reader's
    LoaderThreads::Gathers gathers;   // theirs, set under the mutex where a loader takes it: its pictures are asked for with them
    std::atomic<bool> hastened{false};  // another one wants it since: its pictures wait for no others
    bool pooled = false;
    bool light = false;               // holds nothing on the CPU while it waits: loader threads finish all its parts
    std::atomic<std::uint32_t> open_parts{0};  // its textures not loaded yet, and one while they are asked for
    std::atomic<bool> decoded{false};  // set under the mutex, before a decode job signals its counter
    std::atomic<bool> begun{false};    // under the mutex: `done` counts the decode job, or it needs none
    Stage stage = Stage::Queued;      // under the mutex
    std::uint32_t refs = 0;
    std::uint32_t chunk_refs = 0;     // of refs, those that also hold the probe or lamp picture of this id
    bool ours = false;                // bound here, so released here
    bool scene_owned = false;         // requested by a prefab bind group: AssetOwner::Scenes
    bool awaited = false;             // the renderer waits for its end (want_assets): one reference until then
    std::uint64_t document = 0;       // the awaited document it is a part of (want_document)
    std::uint64_t part_turn = 0;      // under the mutex: its place among the documents' parts, by when a loader took it
    std::vector<std::uint64_t> ahead_groups;  // Assets.Bind groups waiting for its end: one reference each until then
    bool need_skin = false;           // under the mutex; the read's skin settles it when the read ends
    std::atomic<bool> skin_probe{false};          // an Assets.Bind asked for the mesh: its skin binds when the model has one
    bool skin_wanted = false;         // a later want asked for the skin while it was read or decoded: read again with it once bound
    bool skin_ok = false;
    std::function<void()> publish;    // under the mutex: takes the poses over to the changed model, called before its mesh binds
    bool published = false;           // it was: the next upload step binds the mesh
    assets::MeshSkin skin;
    bool bounds_ready = false;
    schema::Vec3 bounds_min{}, bounds_max{};
    bool replace = false;             // a release changed it: its earlier binding goes in the upload step that binds it again
    bool renewed = false;             // it came to replace one
    std::uint64_t model = 0;          // under the mutex: it replaces a mesh of this changed model or a material of this changed texture set, which go in together
    std::string ahead;                // the store key its material waits under while its pipelines are made
    bool stale = false;               // a release changed it while it was read or decoded: read again once bound
    std::uint64_t generation = 0;     // of the database it was read from
    bool alone = false;               // its textures are read for it, whatever the store holds
    bool lost = false;                // a texture it counted on left the store: read again, alone
    LoadClaims::Claim claim;          // under the mutex: it loads this mesh for every stream of the renderer, until it is bound
    LoadClaims::Claim use;            // under the mutex: while it is bound and `ours`
    std::weak_ptr<const void> other;  // with `waits_for_other`: the claim of the stream that loads it
    bool waits_for_other = false;     // nothing is read for it here
    bool bound_by_other = false;      // `other` is that stream's use: nothing to wait for
    std::vector<std::pair<std::string, std::string>> uses;  // the store keys its binding reads, each with its project file
    bool missed = false;              // a picture or graph it names is missing: read again when files come
    bool freed = false;               // the renderer freed what was bound while it was Bound
    std::vector<assets::MeshPrimitive> prims;  // read, given to the decode job
    core::Sha256 model_hash;
    assets::MeshHead head;
    std::vector<std::string> level_files;
    bool refining = false, textures_pending = false;
    std::shared_ptr<std::function<void()>> on_detail_change;
    bool want_detail = true, view_pending = false, near_view = false;
    double view_height = 0;
    bool levels_later = false;        // bound at its full level, the others are wanted once it is uploaded
    std::vector<assets::MeshBlob> blobs;
    std::vector<std::vector<MeshStore::PreparedLod>> parts;
    std::vector<LoadedPart> made;     // instead of blobs and parts, where a loader thread made them
    MaterialAsset material;
    std::unique_ptr<ProjectDiffusion> diffusion;
    std::uint64_t material_content = 0;  // of `material` or `prepared_graph`, what the bind compares
    std::string material_error, expected;  // why no material, and where its file is looked for
    PreparedGraphMaterial prepared_graph;
    std::vector<std::string> model_mat_issues;
    std::string model_mat_label;
    std::shared_ptr<const assets::Model> held_model;
    std::vector<Texture> textures;
    std::size_t next_texture = 0;     // textures uploaded so far
    std::vector<PreparedTerrainArray> terrain_arrays;
    std::size_t next_terrain_array = 0;
    bool terrain_pack_error = false;
    std::string terrain_pack_error_text;
    SkyboxMaterial skybox;
    std::vector<PreparedSkyboxTex> skybox_textures;
    std::size_t next_skybox_tex = 0;
    std::unique_ptr<PreparedExtraDoc> extra;
    std::uint64_t asset = 0;          // an Environment entry of a picture: its id, `id` is one of the entry's own
    std::uint8_t pictures = 0;        // Renderer::AssetPart of that picture
    std::uint8_t more_pictures = 0;   // under the mutex: asked for while it was read or decoded
    std::uint8_t unread_pictures = 0; // of `pictures`, those the file gave nothing for
    std::uint64_t profile_at = 0;     // VolumeStack::given_serial when it was asked to replace a profile
    std::shared_ptr<SpritePage> sprite;  // a sprite's page, shared by every entry wanted while it was read
    TextureStore::TouchLog touched;   // what the material's binding added and read
    std::uint64_t bytes = 0;
    std::uint64_t cpu_bytes = 0;
    std::vector<std::uint64_t> prefab_groups;
    std::vector<std::weak_ptr<StreamedAssets::SceneBind>> scene_loads;
    jobs::Counter done;               // the decode job's

    // Everything of it is read and decoded; copies of its textures may still be on their way.
    [[nodiscard]] bool loaded() const noexcept { return begun.load(std::memory_order_acquire) && decoded.load(std::memory_order_acquire) && done.done(); }
};

// The levels of a mesh that draws at its full one: a loader thread derives and makes them, an upload step adds them.
struct LevelSet {
    Renderer::WantedLevels want;
    std::optional<LoaderThreads::Detail> rank;
    std::vector<std::string> files;
    bool begun = false, ok = false, skin = false;
    std::vector<assets::MeshBlob> blobs;                      // of a mesh with a skin or shapes
    std::vector<assets::Mat4> inverse_bind;
    std::vector<std::vector<MeshStore::PreparedLod>> parts;  // of each primitive, below the full level
    std::vector<LoadedPart> made;                             // instead of blobs and parts, where a loader thread made them
    std::uint64_t bytes = 0;
    std::shared_ptr<const assets::ParsedModel> model;        // held when its job began, for the job's reads
    bool by_loader = false;
    std::atomic<bool> through{false};                         // under the mutex, where a loader thread makes them
    jobs::Counter done;                                      // the job's, where none does

    [[nodiscard]] bool ended() const noexcept { return by_loader ? through.load(std::memory_order_acquire) : done.done(); }
    [[nodiscard]] bool arrived() const noexcept { return ended() && std::ranges::all_of(made, &LoadedPart::ended); }
};
// What one database holds otherwise than another: the assets' ids, a model's parts among them, and the files.
struct Changes {
    std::vector<std::uint64_t> ids;
    std::vector<std::string> paths;
    std::vector<Renderer::StoreName> names;  // of the files, sorted
    bool arrived = false;  // a file is new, or under a new path
    std::map<std::string, std::uint64_t, std::less<>> sets;  // the files of the changed texture sets, each with its set: the materials that read one go in together

    // Two sets that share a file are one.
    void add_set(std::uint64_t set, std::span<const std::string> files) {
        for (const std::string& file : files)
            if (const auto at = sets.find(file); at != sets.end() && at->second != set)
                for (const std::uint64_t other = at->second; auto& of : sets) if (of.second == other) of.second = set;
        for (const std::string& file : files) sets.insert_or_assign(file, set);
    }
    void add(const Changes& more) {
        ids.insert(ids.end(), more.ids.begin(), more.ids.end());
        names.insert(names.end(), more.names.begin(), more.names.end());
        std::ranges::sort(ids);
        std::ranges::sort(names, [](const Renderer::StoreName& a, const Renderer::StoreName& b) { return a.key != b.key ? a.key < b.key : a.set > b.set; });  // of two the one that names a set
    }
};

bool same_import(const assets::AssetRecord& a, const assets::AssetRecord& b) {
    return a.content_hash == b.content_hash && a.imported == b.imported && a.intermediate_dir == b.intermediate_dir && a.import_settings == b.import_settings;
}

Changes changes_between(const assets::Database* old, const assets::Database& fresh) {
    Changes out;
    std::set<std::string, std::less<>> textures;
    std::vector<const assets::AssetRecord*> models;
    const auto add = [&out](const assets::AssetRecord& r) {
        out.ids.push_back(r.id.value);
        for (const assets::SubAsset& sub : r.subassets) out.ids.push_back(sub.id.value);
        out.paths.push_back(r.path);
        if (!assets::is_texture_set_path(r.path)) return;
        std::vector<std::string> files{r.path};
        files.insert(files.end(), r.dependencies.begin(), r.dependencies.end());
        out.add_set(r.id.value, files);
    };
    const std::deque<assets::AssetRecord>& records = fresh.records();
    for (const assets::AssetRecord& r : records) {
        const bool imports = r.kind == assets::Kind::Model || r.kind == assets::Kind::Texture;
        const auto was = old != nullptr ? old->find(r.id) : nullptr;
        // an import on its way changes the record once more when it is done
        const bool renamed = was != nullptr && was->path != r.path;
        if (was == nullptr || renamed || ((!imports || r.imported) && !same_import(*was, r))) {
            add(r);
            out.arrived = out.arrived || was == nullptr || renamed;
            if (was != nullptr) for (const assets::SubAsset& sub : was->subassets) out.ids.push_back(sub.id.value);
            if (renamed) out.paths.push_back(was->path);
            if (renamed && r.kind == assets::Kind::Texture) textures.insert(was->path);
            if (r.kind == assets::Kind::Texture) textures.insert(r.path);
        } else if (r.kind == assets::Kind::Model) {
            models.push_back(&r);
        }
    }
    // a model's materials take the import settings of the picture files its import found
    if (!textures.empty())
        for (const assets::AssetRecord* r : models) {
            const core::json::Value* t = r->metadata.find("textures");
            if (t == nullptr || t->type() != core::json::Type::Array) continue;
            for (const core::json::Value& x : t->as_array())
                if (const core::json::Value* f = x.find("file"); f != nullptr && f->type() == core::json::Type::String && textures.contains(f->as_string())) {
                    out.paths.push_back(r->path);
                    for (const assets::SubAsset& sub : r->subassets) if (sub.name.starts_with("material:")) out.ids.push_back(sub.id.value);
                    break;
                }
        }
    if (old != nullptr)
        for (const assets::AssetRecord& r : old->records()) if (fresh.find(r.id) == nullptr) add(r);
    std::sort(out.ids.begin(), out.ids.end());
    const auto manifest = fresh.manifest_snapshot();
    out.names = texture_store_names(*manifest, out.paths);
    std::map<std::uint64_t, std::uint64_t> set_of;  // by the file's asset
    for (const auto& [file, set] : out.sets) if (const assets::ManifestEntry* e = manifest->find_path(file); e != nullptr) set_of.emplace(e->id.value, set);
    for (Renderer::StoreName& n : out.names) if (const auto at = set_of.find(n.asset); at != set_of.end()) n.set = at->second;
    return out;
}

// The entry of a picture as the probes, lamps or callers read it: another one than that of a sprite or a chunk's asset of the same id.
std::uint64_t part_entry(std::uint64_t asset) {
    std::uint64_t h = core::hash_combine(core::fnv1a64("environment-picture"), asset);
    while (core::is_script_local_id(h)) h = core::hash_combine(h, asset);
    return h;
}

struct AheadGroup {
    std::uint32_t pending = 0, failed = 0;
};

// An awaited document until both parts ended.
struct DocumentRead {
    std::shared_ptr<StreamedAssets::SceneBind> load;
    std::string scene;
    std::vector<std::uint64_t> parts;                // the entries not ended
    AwaitedDocumentEnd end;                          // what the ended parts brought
};
struct PrefabGroup {
    std::uint64_t id = 0;
    std::string name;
    std::vector<std::uint64_t> asset_ids;
    std::size_t remaining = 0;
};

std::string hex16(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}


bool is_bound(Stage s) { return s == Stage::Bound || s == Stage::Failed; }

bool valid_derived_2d_blob(const assets::TextureBlob& blob) noexcept {
    if (blob.faces != 1 || blob.width == 0 || blob.height == 0 || blob.mips.empty()) return false;
    for (std::size_t m = 0; m < blob.mips.size(); ++m) {
        if (blob.mips[m].width != std::max(1u, blob.width >> m) || blob.mips[m].height != std::max(1u, blob.height >> m)) return false;
    }
    return true;
}

std::uint64_t blob_bytes(const assets::TextureBlob& blob) noexcept {
    std::uint64_t total = 0;
    for (const assets::TextureMip& m : blob.mips) total += m.bytes.size();
    return total;
}

std::string resolve_manifest_path(const assets::Manifest& manifest, const std::string& reference) {
    if (reference.rfind("guid:", 0) == 0) {
        const assets::ManifestEntry* lm = manifest.find_legacy(reference.substr(5));
        return lm != nullptr ? lm->path : std::string();
    }
    if (reference.size() == 16) {
        if (const assets::AssetId parsed = assets::AssetId::parse(reference); parsed.valid()) {
            const assets::AssetId resolved = manifest.resolve(parsed);
            if (const assets::ManifestEntry* lm = manifest.find(resolved)) return lm->path;
            if (const auto part = manifest.find_part(resolved); part.first != nullptr) return part.first->path;
            return {};
        }
    }
    return reference;
}

// The import settings as the build's plan reads them, so the streamed bind asks for the form the build derived.
bool read_texture_import(const assets::Manifest& manifest, const std::string& path, MaterialTextureImport& out) {
    const assets::ManifestEntry* me = manifest.find_path(path);
    return me != nullptr && texture_import_from_settings(assets::texture_effective_settings(&me->settings), out);
}

// A model's map as a scene binds it: the settings of the picture file its import found, a normal map by the slot of the model that names it.
bool read_model_map_import(assets::Database& source, const assets::Manifest& manifest, const std::string& reference, MaterialTextureImport& out) {
    std::string model, image;
    assets::ModelTextureRole role = assets::ModelTextureRole::Color;
    if (!assets::parse_model_texture_reference(reference, model, role, image)) return false;
    if (const std::string file = assets::model_texture_file(source, reference); !file.empty()) (void)read_texture_import(manifest, file, out);
    out.normal_map = role == assets::ModelTextureRole::Normal;
    return true;
}

bool compute_mesh_bounds(std::span<const assets::MeshPrimitive> prims, schema::Vec3& lo, schema::Vec3& hi) noexcept {
    MeshBounds bounds;
    for (const auto& prim : prims) bounds.include(prim, false);
    return bounds.get(lo, hi);
}

// A chunk's far-field set: checked, prepared and made by a loader thread, then added whole.
struct ProxySet {
    std::uint32_t chunk = 0;
    std::string key;
    std::vector<std::uint8_t> package;
    std::span<const std::uint8_t> index;
    std::vector<std::span<const std::uint8_t>> cells;
    std::vector<Renderer::PreparedHlodProxy> prepared;
    std::uint64_t bytes = 0, held = 0;
    std::string error;
    bool ok = false;
    std::vector<LoadedPart> made;   // the mesh of each prepared proxy, where a loader thread made it
    Stage stage = Stage::Decoding;  // under the mutex: Decoding, Bound or Failed
    bool read = false;              // under the mutex: its loader is through
    [[nodiscard]] bool arrived() const { return read && std::ranges::all_of(made, [](const LoadedPart& p) { return p.mesh.ticket.ended(); }); }
};

// index.json and every cell file checked against its entry, as load_scene_hlod reads a scene's folder, then the GPU vertices.
void prepare_proxy_set(ProxySet& p) {
    core::json::Value v;
    core::json::ParseError perr;
    assets::HlodIndex index;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(p.index.data()), p.index.size()), v, perr) || !assets::parse_hlod_index(v, index, p.error)) {
        if (p.error.empty()) p.error = "index.json is not readable JSON";
        return;
    }
    if (index.cells.size() != p.cells.size()) { p.error = "index.json names " + std::to_string(index.cells.size()) + " cells, the package holds " + std::to_string(p.cells.size()); return; }
    std::vector<assets::HlodProxy> proxies(p.cells.size());
    for (std::size_t i = 0; i < p.cells.size(); ++i) {
        const assets::HlodIndexCell& c = index.cells[i];
        if (!assets::deserialize_hlod(p.cells[i], proxies[i], p.error)) { p.error = c.file + ": " + p.error; return; }
        const assets::HlodProxy& x = proxies[i];
        if (x.cell_x != c.x || x.cell_z != c.z || !(x.digest == c.digest) || x.members != c.members || x.cell_size != index.settings.cell_size) { p.error = c.file + ": does not match its index entry"; return; }
        proxies[i].has_frame = index.has_frame;
        for (int k = 0; k < 3; ++k) proxies[i].frame_ecef[k] = index.frame_ecef[k];
    }
    p.prepared = Renderer::prepare_hlod_proxies(proxies);
    p.bytes = Renderer::hlod_upload_bytes(p.prepared);
    p.ok = true;
}

}  // namespace

struct StreamedAssets::Impl {
    PlaceQuery place_query;
    HeadReads heads;
    std::vector<HeadRequest> head_requests;
    std::map<std::uint32_t, LoadSet> chunk_sets;
    struct ChunkPlan {
        std::uint32_t chunk;
        HeadRequest request;
    };
    std::deque<std::shared_ptr<ChunkPlan>> plans;
    std::map<std::uint32_t, std::shared_ptr<ChunkPlan>> planning;

    // Under the mutex: one more wants an asset that is being read or loaded. Nobody waits for the rest of the chunk that came first with it.
    void wanted_beside(Entry& e) {
        if (is_bound(e.stage) || e.gathers.empty() || e.hastened.exchange(true)) return;
        loaders.open(e.gathers);
    }

    void admit(std::uint32_t chunk, HeadRequest request, LoadSet set) {
        auto& list = chunks[chunk];
        list = std::move(request.ids);
        if (renderer.coarse_loading()) head_requests.push_back({list, std::move(request.groups)});
        const auto gather = std::make_shared<LoaderThreads::Gather>();
        for (const std::uint64_t id : list) {
            if (core::is_script_local_id(id)) continue;
            std::unique_ptr<Entry>& e = entries[id];
            if (!e) {
                e = std::make_unique<Entry>();
                e->id = id;
                e->key = hex16(id);
                reads.push_back(id);
                ++c.requested;
            } else if (released(*e)) {
                reread(e, false);
                ++c.requested;
            }
            if (e->stage == Stage::Queued) e->coming.join(loaders, gather);
            else wanted_beside(*e);
            request_detail(*e, set);
            ++e->refs;
            ++e->chunk_refs;
        }
        chunk_sets[chunk] = std::move(set);
    }

    std::set<std::uint64_t> head_materials;
    std::shared_ptr<std::set<std::uint64_t>> changed_heads = std::make_shared<std::set<std::uint64_t>>();
    std::vector<std::shared_ptr<SceneBind>> scene_sets;

    void check_textures(Entry& e) {
        auto& store = renderer.textures();
        e.textures_pending = e.view_pending = false;
        if (e.want_detail) store.want_head_detail(e.uses, e.view_height, e.near_view,
                                                   e.material.surface.alpha_clip || e.material.particle.alpha_clip || e.kind == Kind::GraphMaterial);
        for (const auto& use : e.uses) {
            e.textures_pending |= !store.head_whole(use.first);
            e.view_pending |= store.head_pending(use.first);
        }
        e.want_detail = false;
        if (e.textures_pending || e.on_detail_change) return;
        for (const auto& use : e.uses) {
            const auto it = store.chains_.find(use.first);
            if (it == store.chains_.end() || !it->second.head_failed) continue;
            if (!e.on_detail_change) e.on_detail_change = std::make_shared<std::function<void()>>(
                [changed = changed_heads, id = e.id] { changed->insert(id); });
            auto& observers = it->second.observers;
            observers.emplace_back(e.on_detail_change);
        }
    }
    void request_detail(Entry& e, const LoadSet& set) {
        if (!renderer.coarse_loading()) return;
        const auto demand = set.demands.find(e.id);
        e.view_height = std::max(e.view_height, demand == set.demands.end() ? kFineHeight : demand->second.height);
        e.near_view |= set.needs_fine(e.id);
        e.want_detail = true;
        if (e.stage == Stage::Bound && e.textures_pending) {
            e.view_pending |= e.near_view;
            head_materials.insert(e.id);
        }
    }

    [[nodiscard]] LoadDetail detail() const { return renderer.coarse_loading() ? LoadDetail::Coarse : LoadDetail::Whole; }

    bool complete(std::span<const std::uint64_t> ids, LoadDetail wanted, const LoadSet& set) const {
        return set.ready(ids, wanted, [&](auto id) {
            const Entry* e = entry_of(id);
            if (!e || e->stage == Stage::Failed || released(*e)) return true;
            if (e->stage != Stage::Bound) return false;
            if (wanted == LoadDetail::Coarse && !set.needs_fine(id)) return true;
            if (e->refining) return false;
            if (wanted == LoadDetail::Whole ? e->textures_pending : e->view_pending) return false;
            return true;
        }, [&](auto id, auto fine) {
            const Entry* e = entry_of(id);
            return e && e->stage == Stage::Bound && !e->freed &&
                (id == fine ? e->head.reverse : std::ranges::find(e->head.covers, fine) != e->head.covers.end());
        });
    }
    Renderer& renderer;
    std::unordered_set<std::uint64_t> world_materials;
    std::atomic<std::uint32_t> derivations_running{0};
    std::atomic<std::uint64_t> derivations_started{0}, derivations_ended{0};
    scene::Project& given;                  // the caller's, for the start alone
    std::string folder;                     // its folder
    std::unique_ptr<scene::Project> project;  // its own: a stream that ends may outlive the caller's
    std::shared_ptr<assets::Database> db;       // the reader thread's, swapped under the mutex by refresh
    std::unique_ptr<assets::Database> hurry_db; // main thread only, for Queued-stage metadata hurries
    GraphGuidCache reader_guids;                // the readers'
    std::shared_ptr<const GraphGuidMap> hurry_guids;  // main thread only
    // the same of an index the reader opened beside the frame, for the next hurry
    std::unique_ptr<assets::Database> next_hurry_db;
    std::shared_ptr<const GraphGuidMap> next_hurry_guids;
    std::uint64_t generation = 0, hurry_generation = 0, next_hurry_generation = 0;
    bool reopen = false;                        // under the mutex: a refresh came during the first opening, which begins again
    bool refresh_again = false;                 // under the mutex: one came while a changed index opened, which is opened once more after `poll`
    // under the mutex: whether a build's packs answer the project, and what was asked of them for the assets read next
    bool packed = false, asking_first = false;
    std::unordered_map<std::uint64_t, std::uint64_t> first_asked;  // by asset, its bytes of `first_bytes`
    std::uint64_t first_bytes = 0;
    assets::KeptModels kept_models{[this, most = g_kept_model_bytes.load(std::memory_order_relaxed)](std::uint64_t bytes) { return most != 0 ? bytes <= most : space.fits(bytes); }};  // whose next meshes are still to be read, or their levels to be derived
    bool files_in_turn = false;                 // under the mutex: the wanted model files do not fit in there together
    bool short_of_memory = false;               // under the mutex: until reads and levels are over a model file goes with its last read, not with its last upload
    bool levels_due = false;                    // under the mutex: a mesh bound at its full level, its levels not asked for yet
    std::map<std::string, std::uint64_t, std::less<>> changed_paths;  // under the mutex: a file and the generation that changed it
    // what a store key's texels are of, and the aliases one without texels left: the upload changes it under the mutex, the reader asks
    struct Texels { std::uint64_t generation = 0; std::string path; std::vector<std::string> aliases; };
    std::map<std::string, Texels, std::less<>> texels;
    // the upload's: a replaced texture, the key it stood under and the materials that read it until they are bound again
    struct Aside { std::string key, of; std::vector<std::uint64_t> readers; };
    std::vector<Aside> asides;
    std::uint64_t aside_serial = 0;
    std::vector<std::uint64_t> replaced_unwanted;  // under the mutex
    std::vector<std::string> ahead_unwanted;       // under the mutex: materials that waited for an entry that is gone
    std::vector<std::shared_ptr<assets::Database>> retired;  // the reader drops old databases outside the lock
    enum class Beside : std::uint8_t { None, Open, Opened, OpenFailed, Refresh, Refreshing, Refreshed, RefreshFailed };
    Beside beside = Beside::None;               // under the mutex: what the reader opens for the owner's `poll`
    Databases arrived;
    std::shared_ptr<assets::Database> arrived_index;
    Changes arrived_changes;
    std::string beside_error;
    std::string texture_profile;                // empty: built table's profile else desktop
    std::atomic<std::uint32_t> impostor_frames{RenderSettings{}.impostor_frames}, impostor_frame_size{RenderSettings{}.impostor_frame_size};
    std::map<std::string, int, std::less<>> global_keywords;
    ModelReader model_reader;
    // under the mutex: shader graphs the reader prepared whose material schema types the owner registers
    std::vector<std::pair<std::shared_ptr<const GraphMaterialSource>, std::string>> graph_schemas;
    mutable std::mutex mutex;
    std::condition_variable wake, moved;
    std::unordered_map<std::uint64_t, std::unique_ptr<Entry>> entries;
    std::unordered_map<std::uint32_t, std::vector<std::uint64_t>> chunks;
    std::map<std::uint64_t, PrefabGroup> prefab_groups;
    std::map<std::uint64_t, AheadGroup> ahead_groups;
    std::map<std::uint64_t, DocumentRead> documents;  // by serial
    std::map<HeldItem, HeldFrom> held_items;                // under the mutex: what documents brought and the renderer still holds
    std::size_t first_parts = 0;                      // documents' first parts not ended: materials wait for their camera targets
    std::map<std::string, std::vector<core::Sha256>, std::less<>> far_fields;  // the upload's: the cells of the sets it added
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> told;  // under the mutex: what each part of a scene lacked when it was read last
    std::unordered_set<std::uint64_t> warned_materials;  // under the mutex
    std::map<std::string, std::pair<assets::CubeMapping, std::uint64_t>, std::less<>> refused_cubes;  // under the mutex: by file, the mapping and image last named as no cube
    // under the mutex: what a chunk, a prefab or a script asked for; what only the renderer waits for; of that the nearest first
    std::deque<std::uint64_t> reads, awaited_reads, nearest_reads;
    std::deque<std::uint64_t> held_reads;  // under the mutex: what is left of the held model files, before the asset whose file would push one out
    bool awaited_turn = false;
    std::uint64_t order_seen = 0;          // the upload step's: the renderer's order `nearest_reads` holds
    std::vector<Entry*> uploads;           // decoding or bound whole at upload, in the order they were read
    std::int64_t until = FrameTime::kWhole;  // the upload step's end, for what it copies itself
    bool covered = false;                    // the step's: nothing a player watches
    bool recorded = true;                  // the upload step's: a frame is recorded between the steps, so a pipeline waited for gets made
    std::uint64_t reserved = 0;            // under the mutex: what the decodes of them hold at most, until the store has it
    std::vector<std::uint64_t> unwanted;   // bound here and named by no chunk: freed by the next upload steps
    static constexpr std::size_t kReleasePart = 32;  // of them between two looks at the step's time
    std::unordered_set<std::uint64_t> departed;  // the last frame can still report a missing picture
    std::deque<std::uint64_t> picture_drops;     // volume and picture entries, in order of last use
    std::vector<std::uint64_t> releasing;  // removed from entries, still being unbound by the upload
    struct SpriteRead { std::uint64_t generation = 0; std::weak_ptr<SpritePage> page; };
    std::map<std::uint64_t, SpriteRead> sprite_reads;  // under the mutex: sprite pages read, by page id
    // under the mutex: what `take` leaves to the next upload step, which may ask the renderer what is bound
    bool follows_scenes = false, follows_pages = true, adopting = false;
    bool watches = false;                            // under the mutex: the reader looks for changed files of the project itself
    Changes scene_changes, prefab_changes;          // for what the scenes bound; the same again for the prefabs read meanwhile
    std::vector<std::uint64_t> environment_changed;  // bound Environment entries to read again
    LoaderThreads& loaders;                // the renderer's
    LoadRoom& space;                       // the loaders'
    std::shared_ptr<PreparedBytes> prepared = std::make_shared<PreparedBytes>(g_prepared_bytes, loaders.room());
    std::size_t loads = 0;                 // under the mutex: parts and reads of this stream the loaders have not ended
    // under the mutex: loaders sent to the queue, of them those with an asset in hand, and what they read that no loader makes whole
    std::size_t readers = 0, reading = 0;
    struct Decode { Entry* e = nullptr; std::shared_ptr<assets::Database> source; LoaderThreads::Coming coming; };
    std::deque<Decode> to_decode;
    bool heading = false;                  // under the mutex: heads are read, and assets after them
    std::vector<std::uint64_t> room_waits;  // under the mutex: assets whose model file finds no room until another read ended
    std::map<std::uint64_t, std::vector<std::uint64_t>> model_waits;  // under the mutex: by the model whose file a loader reads, the assets that wait for it
    std::uint64_t parts_taken = 0;         // under the mutex: documents' parts given to a loader
    std::set<std::uint64_t> parts_in_hand; // under the mutex: of them those not in `uploads` yet
    std::uint64_t handed_bytes = 0;        // the owner's thread: of loaded textures, in this step
    StreamedAssetCounters c;
    std::atomic<std::uint64_t> published_bound{0};
    std::atomic<std::uint64_t> groups_uploaded{0};  // c.prefab_groups_uploaded for readers without the mutex
    platform::ThreadHandle thread;
    bool stop = false;
    std::atomic<bool> stopping{false};     // `stop` for the jobs, which take no mutex for it
    std::atomic<bool> reader_ended{false};
    std::uint32_t hurrying = 0;
    std::atomic<bool> hurried_now{false};  // `hurrying` for the reader's hand to the loaders
    // far-field sets: by serial, the current serial of each chunk, the sets to add in request order, the sets dropped
    std::map<std::uint64_t, std::unique_ptr<ProxySet>> proxy_sets;
    std::unordered_map<std::uint32_t, std::uint64_t> proxy_of;
    std::vector<std::uint64_t> proxy_queue, proxy_drops;
    std::uint64_t proxy_serial = 0;
    std::uint64_t next_extra_id = 0, next_scene_document = 0;
    const std::shared_ptr<const int> lifetime = std::make_shared<const int>(0);
    std::vector<std::unique_ptr<LevelSet>> levels;  // in the order wanted, those with a job first

    std::uint64_t freed_listener = 0;

    Impl(Renderer& r, scene::Project& p) : renderer(r), given(p), loaders(r.loader_threads()), space(*loaders.room()) {
        freed_listener = renderer.add_freed_listener([this](std::span<const std::uint64_t> ids) { on_freed(ids); });
        renderer.hold_textures(this, [this](std::vector<std::string>& keys) { hold_waiting(keys); });
    }
    // A stream is destroyed before its renderer.
    [[nodiscard]] bool closed() {
        if (thread.joinable && !reader_ended.load(std::memory_order_acquire)) return false;
        const std::lock_guard lock(mutex);
        return loads == 0 && std::all_of(uploads.begin(), uploads.end(), [](const Entry* e) { return e->loaded(); }) &&
               std::all_of(proxy_sets.begin(), proxy_sets.end(), [](const auto& p) { return p.second->read; }) &&
               std::all_of(levels.begin(), levels.end(), [](const auto& s) { return s->ended(); });
    }

    void close() {
        if (stopping.exchange(true)) return;
        renderer.remove_freed_listener(freed_listener);
        {
            const std::lock_guard lock(mutex);
            stop = true;
            // the textures of materials that will not be bound any more go with the next sweep
            for (const Entry* e : uploads) if (e->loaded()) renderer.drop_streamed_textures(e->touched);
            // nobody reads these any more, and what was gathered with them does not wait for it
            for (auto& [id, e] : entries) if (e != nullptr && e->stage == Stage::Queued) e->coming.end();
            for (Decode& d : to_decode) d.coming.end();
        }
        renderer.hold_textures(this, nullptr);
        wake.notify_all();
        moved.notify_all();
    }

    ~Impl() {
        close();
        std::optional<core::LoadWait> held;
        if (!closed()) held.emplace("the assets of a stream that ends");
        if (thread.joinable) platform::join_thread(thread);
        {
            std::unique_lock lock(mutex);
            moved.wait(lock, [this] { return readers == 0; });
        }
        for (Entry* e : uploads) wait_loaded(*e);
        {
            std::unique_lock lock(mutex);
            moved.wait(lock, [this] { return loads == 0; });
        }
        for (auto& [id, p] : proxy_sets) {
            std::unique_lock lock(mutex);
            moved.wait(lock, [&set = *p] { return set.read; });
        }
        for (const auto& s : levels) {
            std::unique_lock lock(mutex);
            moved.wait(lock, [&s] { return !s->begun || !s->by_loader || s->ended(); });
            lock.unlock();
            jobs::wait(s->done);
        }
        // another stream of the renderer goes on with what this one leaves
        for (const auto& s : levels) renderer.want_levels(std::move(s->want));
        renderer.end_levels(levels.size());
    }

    // Outside the mutex; the entry stays in `uploads` meanwhile.
    void wait_loaded(Entry& e) {
        {
            std::unique_lock lock(mutex);
            moved.wait(lock, [&e] { return e.begun.load(std::memory_order_acquire); });
        }
        jobs::wait(e.done);
    }
    bool unreserve(Entry& e) {  // under the mutex
        const std::uint64_t held = std::exchange(e.reservation, 0);
        reserved -= held;
        space.sub(held);
        return held != 0;
    }
    // Under the mutex.
    void leave_uploads(std::initializer_list<const std::vector<Entry*>*> all) {
        std::vector<Entry*> gone;
        for (const std::vector<Entry*>* some : all) gone.insert(gone.end(), some->begin(), some->end());
        if (gone.empty()) return;
        std::ranges::sort(gone);
        std::erase_if(uploads, [&](Entry* e) { return std::ranges::binary_search(gone, e); });
        for (Entry* e : gone) unreserve(*e);
    }

    // One primitive's levels through the cache; a derivation that failed leaves the full level.
    assets::MeshBlob derived_levels(assets::Database& source, const assets::MeshPrimitive& prim, const core::Sha256& hash, std::uint32_t count = 0) {
        const assets::MeshTarget target = count != 0 ? assets::MeshTarget::with_levels(count) : assets::MeshTarget{};
        assets::MeshBlob blob;
        std::string error;
        std::optional<DerivationScope> derivation;
        if (!assets::mesh_derived(source.derivations(), hash, prim.name, target)) derivation.emplace(derivations_running, derivations_started, derivations_ended);
        if (!assets::derive_mesh(source.derivations(), prim, hash, target, blob, error)) blob = assets::full_level(prim);
        if (count != 0 && blob.lods.size() > count) blob.lods.resize(count);
        return blob;
    }

    // The mesh store's name of a part of the mesh that wants levels.
    static std::string level_part(const Renderer::WantedLevels& want, std::size_t part) {
        std::string key = want.key.empty() ? hex16(want.mesh) : want.key;
        return part == 0 ? key : key + "#" + std::to_string(part);
    }

    // Under the mutex: nothing here asks for a kept model any more.
    [[nodiscard]] bool models_done() const {
        if (read_queued() || reading != 0 || !levels.empty() || levels_due) return false;
        return short_of_memory || (!kept_models.empty() && to_decode.empty() && uploads.empty());
    }

    // Under the mutex: the kept models all of whose assets are bound, short of memory those all of whose assets are read. While levels are wanted,
    // or a document names meshes by an earlier name, all stay.
    [[nodiscard]] assets::KeptModels::Models models_bound(bool aliases) {
        if (aliases || levels_due || !levels.empty()) return {};
        return kept_models.take_unwanted([this](std::uint64_t asset) {
            const Entry* e = entry_of(asset);
            if (e == nullptr || !short_of_memory) return e != nullptr && !is_bound(e->stage);
            return e->stage == Stage::Queued || (e->stage == Stage::Reading && std::ranges::find(to_decode, e, &Decode::e) == to_decode.end());
        });
    }

    void begin_levels(LevelSet& s, std::shared_ptr<assets::Database> source) {
        s.begun = true;
        s.model = kept_models.model_of(s.want.mesh);
        const auto work = [this, p = &s, source = std::move(source)](LoadUploads::Batch* batch, LoadUploads::Wait wait) {
            std::vector<assets::MeshPrimitive> prims;
            core::Sha256 hash;
            std::string error;
            const assets::AssetRequester requester = assets::AssetRequester::engine("streaming", "mesh levels");
            // a model the job holds is not kept anew: it could push out the one the reader is at
            std::shared_ptr<const assets::ParsedModel> model = std::move(p->model);
            std::optional<assets::KeepModels> keep;
            if (model == nullptr) keep.emplace(kept_models);
            if (stopping.load(std::memory_order_relaxed) || !assets::load_model_primitives(*source, assets::AssetId{p->want.mesh}, prims, hash, error, requester)) return;
            if (p->want.levels != 0 && !prims.empty()) prims.resize(1);  // a plant is its mesh's first primitive
            // a model changed since is read again and wants its own
            if (hash != p->want.model || prims.size() != p->want.parts.size()) return;
            if (assets::MeshSkin skin; p->skin && assets::load_model_skin(*source, assets::AssetId{p->want.mesh}, skin, error, requester)) p->inverse_bind = std::move(skin.inverse_bind);
            keep.reset();
            model.reset();
            const auto origin = mesh_source(*source, p->want.mesh);
            for (const assets::MeshPrimitive& prim : prims) {
                if (stopping.load(std::memory_order_relaxed)) return;
                assets::MeshBlob blob = derived_levels(*source, prim, hash, p->want.levels);
                if (p->want.reverse && blob.lods.size() < 2) return;
                if (blob.lods.size() < p->want.levels)
                    core::emit(core::Severity::Error, "renderer", "a plant draws " + std::to_string(p->want.levels) + " levels, its mesh " + hex16(p->want.mesh) + " derives " + std::to_string(blob.lods.size()) + ": the next start refuses its table");
                std::vector<MeshStore::PreparedLod> lods = missing_levels(blob, p->want.reverse, origin);
                p->bytes += MeshStore::upload_bytes(lods);
                if (batch != nullptr) {
                    LoadedPart& part = p->made.emplace_back(renderer);
                    part.mesh = HeadReads::load_mesh(renderer.meshes(), level_part(p->want, p->made.size() - 1), *batch, lods, wait);
                    if (p->skin) part.skin = renderer.load_skin(batch, blob, p->inverse_bind, wait);
                    continue;
                }
                p->parts.push_back(std::move(lods));
                if (p->skin) p->blobs.push_back(std::move(blob));
            }
            p->ok = true;
        };
        s.by_loader = s.want.reverse ? loaders.queue_width() != 0 : loaders.uploads() != nullptr;
        if (s.by_loader) {
            loaders.run(&s, [this, p = &s, work](LoadUploads::Batch* batch, LoadUploads::Wait wait) {
                work(batch, wait);
                const std::lock_guard lock(mutex);
                p->through.store(true, std::memory_order_release);
                moved.notify_all();
            }, std::move(s.files), s.rank);
            return;
        }
        jobs::JobDesc job;
        job.name = "stream.assets.levels";
        job.subsystem = "renderer";
        job.signal = &s.done;
        job.background = true;
        job.fn = [work] { work(nullptr, LoadUploads::Wait::Yes); };
        jobs::run(std::move(job));
    }

    // Into the entries that still hold the mesh as it was wanted; false when none took any.
    bool add_levels(LevelSet& s) {
        bool took = false, current = true;
        for (std::size_t p = 0; p < std::max(s.parts.size(), s.made.size()); ++p) {
            if (renderer.meshes().find(level_part(s.want, p)) != s.want.parts[p]) { current = false; continue; }
            if (!s.made.empty()) {
                LoadedPart& part = s.made[p];
                loaders.uploads()->order_frame(part.mesh.ticket);
                took = renderer.meshes().hand_over_levels(s.want.parts[p], std::move(part.mesh)) || took;
                const std::uint64_t key = mesh_part_key(s.want.mesh, static_cast<std::uint32_t>(p));
                if (renderer.skin_levels(key) != 0) take_skin(key, part);
                continue;
            }
            took = renderer.meshes().add_levels(s.want.parts[p], s.parts[p]) || took;  // a mesh wanted twice has them from the first
            const std::uint64_t part = mesh_part_key(s.want.mesh, static_cast<std::uint32_t>(p));
            if (p < s.blobs.size() && renderer.skin_levels(part) != 0) (void)renderer.bind_skin(part, s.blobs[p], s.inverse_bind);
        }
        if (took && current) renderer.meshes().join_levels(s.want.parts);  // a renderer draws all parts at the level of the first
        return took;
    }

    // The upload step's part for levels: finished ones in, then further jobs, few while other assets are wanted.
    void level_step(std::uint64_t& spent) {
        for (Renderer::WantedLevels& w : renderer.take_wanted_levels()) {
            auto s = std::make_unique<LevelSet>();
            s->want = std::move(w);
            for (std::uint32_t p = 0; p < s->want.parts.size() && s->want.key.empty(); ++p) s->skin = s->skin || renderer.skin_levels(mesh_part_key(s->want.mesh, p)) != 0;  // a skin, or shapes without one
            const std::lock_guard lock(mutex);
            if (s->want.reverse) if (auto* entry = entry_of(s->want.mesh); entry && entry->stage == Stage::Bound)
                s->files = std::move(entry->level_files);
            levels.push_back(std::move(s));
        }
        bool asked = false;
        {
            const std::lock_guard lock(mutex);
            asked = std::exchange(levels_due, false);
            for (auto& s : levels) {
                if (!s->want.reverse || (s->begun && s->ended())) continue;
                const auto* entry = entry_of(s->want.mesh);
                const LoaderThreads::Detail rank{static_cast<std::uint8_t>(entry && entry->near_view ? 255 : 0), entry ? entry->view_height : 0};
                if (s->begun && s->rank && !s->rank->moved(rank)) continue;
                s->rank = rank;
                if (s->by_loader) loaders.rank(s.get(), rank);
            }
        }
        std::size_t running = 0, added = 0, ended = 0;
        bool full = false;
        for (std::size_t i = 0; i < levels.size();) {
            LevelSet& s = *levels[i];
            if (!s.begun) { ++i; continue; }
            if (!s.ended()) { ++running; ++i; continue; }
            if (!s.arrived()) { ++i; continue; }
            full = full || (s.ok && s.made.empty() && later(s.bytes, spent));
            if (full && s.made.empty()) { ++running; ++i; continue; }  // its bytes wait in memory
            if (s.want.reverse && !std::ranges::all_of(s.made, &LoadedPart::good)) s.ok = false;
            if (s.want.reverse && !s.ok)
                core::emit(core::Severity::Error, "renderer", "could not load fine levels of mesh " + hex16(s.want.mesh) + ", keeping its coarse level");
            const bool took = s.ok && add_levels(s);
            if (took) { (s.made.empty() ? spent : handed_bytes) += s.bytes; ++added; }
            const std::lock_guard lock(mutex);
            if (s.want.reverse) {
                if (auto* entry = entry_of(s.want.mesh); entry && entry->model_hash == s.want.model && entry->stage == Stage::Bound)
                    entry->refining = false;
            }
            if (Entry* e = entry_of(s.want.mesh); took && e != nullptr && e->stage == Stage::Bound && e->ours) { e->bytes += s.bytes; c.resident_bytes += s.bytes; c.resident_peak = std::max(c.resident_peak, c.resident_bytes); }
            levels.erase(levels.begin() + static_cast<std::ptrdiff_t>(i));
            ++ended;
        }
        if (ended != 0) renderer.end_levels(ended);
        std::shared_ptr<assets::Database> source;
        bool idle = false, in_turn = false, queued = false;
        {
            const std::lock_guard lock(mutex);
            c.levels_added += added;
            c.levels_pending = static_cast<std::uint32_t>(levels.size());
            source = arrived_index != nullptr ? arrived_index : db;
            idle = reads.empty() && uploads.empty();
            in_turn = files_in_turn && !kept_models.empty();
            queued = read_queued();
        }
        const bool reverse = std::ranges::any_of(levels, [](const auto& s) { return s->want.reverse && !s->begun; });
        const std::size_t width = reverse && !loaders.uploads() ? loaders.queue_width() : 0;
        const std::size_t most = !idle ? 1 : covered ? std::max(1u, jobs::worker_count()) : std::max(1u, jobs::worker_count() / 4);
        std::size_t gone = 0;
        const auto begin = [&](bool of_held, std::size_t up_to) {
            for (std::size_t i = 0; i < levels.size() && (running < up_to || (reverse && (loaders.uploads() || running < width))) && source != nullptr && !stopping.load(std::memory_order_relaxed);) {
                LevelSet& s = *levels[i];
                const bool body = s.want.reverse && (loaders.uploads() || running < width);
                if (s.begun || (!body && (running >= up_to || (of_held && !kept_models.holds(s.want.mesh))))) { ++i; continue; }
                if (!s.want.parts.empty() && renderer.meshes().find(level_part(s.want, 0)) == s.want.parts.front()) { begin_levels(s, source); ++running; ++i; continue; }
                const std::lock_guard lock(mutex);  // released or bound anew since: nobody draws what its job would derive
                levels.erase(levels.begin() + static_cast<std::ptrdiff_t>(i));
                c.levels_pending = static_cast<std::uint32_t>(levels.size());
                ++gone;
            }
        };
        // of files that do not fit together the held ones' first, then the next file's, once no read and no job needs a held one
        begin(in_turn, most);
        if (in_turn && !queued) begin(false, 1);
        if (gone != 0) renderer.end_levels(gone);
        if ((asked || ended + gone != 0) && levels.empty()) wake.notify_one();  // the reader gives back what it kept for them
    }

    // Under the mutex: an entry the renderer or Assets.Bind groups wait for ended; their references go, the renderer is told after.
    // `held`: Renderer::asset_bound_now asked before the mutex; a group counts the id failed exactly when it is false.
    void end_awaited(Entry& e, std::vector<std::pair<std::uint64_t, bool>>& ended, bool read, bool held) {
        for (const auto& waiting : e.scene_loads) {
            if (e.refs != 0) --e.refs;
            if (c.assets_pending != 0) --c.assets_pending;
            if (const auto load = waiting.lock()) {
                if (!held) load->missing.store(e.id, std::memory_order_relaxed);
                load->pending.fetch_sub(1, std::memory_order_release);
            }
        }
        e.scene_loads.clear();
        for (const std::uint64_t g : e.ahead_groups) {
            if (e.refs != 0) --e.refs;
            if (c.ahead_pending != 0) --c.ahead_pending;
            if (read && e.stage == Stage::Bound && e.kind != Kind::Foreign) c.ahead_bytes += e.bytes;
            const auto it = ahead_groups.find(g);
            if (it == ahead_groups.end()) continue;
            if (it->second.pending != 0) --it->second.pending;
            if (!held) ++it->second.failed;
        }
        e.ahead_groups.clear();
        if (!e.awaited) return;
        e.awaited = false;
        if (e.refs != 0) --e.refs;
        if (c.assets_pending != 0) --c.assets_pending;
        ended.emplace_back(e.id, read);
    }

    // Under the mutex: the next read is a document's first part, which materials wait for: it passes the cap, what stands behind it does not.
    [[nodiscard]] bool first_part_next() const { return first_parts != 0 && !reads.empty() && first_part(reads.front()); }
    [[nodiscard]] bool first_part(std::uint64_t id) const {
        const Entry* e = entry_of(id);
        return e != nullptr && e->extra != nullptr && e->extra->part == DocumentPart::First;
    }

    // Under the mutex: a document's part ended, its entry goes; the document ends with the other one.
    void end_part(std::uint64_t entry, std::vector<AwaitedDocumentEnd>& ended) {
        const auto it = entries.find(entry);
        if (it == entries.end() || it->second->document == 0) return;
        Entry& e = *it->second;
        if (e.cpu_bytes != 0) sub_prepared_bytes(e.cpu_bytes);
        if (e.extra != nullptr && e.extra->part == DocumentPart::First && first_parts != 0) --first_parts;
        if (c.assets_pending != 0) --c.assets_pending;
        if (const auto d = documents.find(e.document); d != documents.end()) {
            if (e.extra != nullptr) {
                std::move(e.extra->expected.begin(), e.extra->expected.end(), std::back_inserter(d->second.end.kept));
                d->second.end.named.insert(d->second.end.named.end(), e.extra->named.begin(), e.extra->named.end());
                d->second.end.lacking = d->second.end.lacking || e.extra->lacking;
                if (d->second.load && e.extra->part == DocumentPart::Rest) {
                    d->second.load->draws = std::move(e.extra->draws);
                    d->second.load->skins = std::move(e.extra->skins);
                }
            }
            std::erase(d->second.parts, entry);
            if (d->second.parts.empty()) {
                d->second.end.serial = d->first;
                if (auto& load = d->second.load) {
                    load->end = std::move(d->second.end);
                    load->document_pending = false;
                    load->pending.fetch_sub(1, std::memory_order_release);
                } else ended.push_back(std::move(d->second.end));
                documents.erase(d);
            }
        }
        entries.erase(it);
    }

    void tell(std::vector<AwaitedDocumentEnd>&& ended) {
        for (AwaitedDocumentEnd& d : ended) renderer.finish_awaited_document(std::move(d));
    }

    void tell(const std::vector<std::pair<std::uint64_t, bool>>& ended) {
        for (const auto& [id, read] : ended) renderer.finish_awaited_asset(id, read);
    }

    // The fault switch holds what the renderer awaits back from upload.
    static bool held_back(const Entry& e) { return (e.awaited || e.document != 0 || !e.ahead_groups.empty() || !e.scene_loads.empty()) && g_hold_prefab_commits.load(std::memory_order_relaxed); }

    void sub_prepared_bytes(std::uint64_t delta) { prepared->sub(delta); }

    void hold(std::int64_t delta) {
        c.proxy_cpu_bytes = static_cast<std::uint64_t>(static_cast<std::int64_t>(c.proxy_cpu_bytes) + delta);
        c.proxy_cpu_peak = std::max(c.proxy_cpu_peak, c.proxy_cpu_bytes);
    }

    // Under the mutex released: the set into the renderer; true once it is bound or failed.
    bool upload_proxies(ProxySet& p, std::uint64_t& spent) {
        if (!std::ranges::all_of(p.made, &LoadedPart::good)) p.made.clear();  // lost: the frame uploads the set itself
        const std::uint64_t bytes = p.made.empty() ? p.bytes : 0;
        if (p.ok && later(bytes, spent)) return false;
        std::string error;
        Renderer::MadeProxy made;
        if (!p.made.empty()) made = [&](std::size_t i, std::string_view key) { return take_mesh(key, p.made[i]); };
        const bool added = p.ok && renderer.add_streamed_hlod_set(p.key, p.prepared, error, made);
        if (!p.ok || !added) {
            const std::string& reason = p.ok ? error : p.error;
            core::emit(core::Severity::Warning, "renderer", "far-field set " + p.key + ": " + (reason.empty() ? std::string("unknown error") : reason));
        }
        const std::lock_guard lock(mutex);
        p.stage = added ? Stage::Bound : Stage::Failed;
        if (added) {
            ++c.proxy_sets_bound;
            spent += bytes;
            c.proxy_upload_bytes += p.bytes;
            c.proxy_gpu_bytes += p.bytes;
            c.proxy_gpu_peak = std::max(c.proxy_gpu_peak, c.proxy_gpu_bytes);
        } else {
            ++c.proxy_sets_failed;
        }
        hold(-static_cast<std::int64_t>(p.held));
        p.held = 0;
        p.package = {};
        p.cells.clear();
        p.prepared = {};
        p.made.clear();
        return true;
    }

    // The upload step's far-field part: dropped sets leave the renderer, then finished sets are added in the order asked for.
    void proxy_step(std::uint64_t& spent) {
        std::vector<std::uint64_t> drops, queue;
        {
            const std::lock_guard lock(mutex);
            drops.swap(proxy_drops);
            queue = proxy_queue;
        }
        for (const std::uint64_t id : drops) {
            std::unique_ptr<ProxySet> p;
            {
                const std::lock_guard lock(mutex);
                const auto it = proxy_sets.find(id);
                if (it == proxy_sets.end()) continue;
                if (!it->second->read) { proxy_drops.push_back(id); continue; }  // its loader holds its bytes: a later step
                p = std::move(it->second);
                proxy_sets.erase(it);
                std::erase(proxy_queue, id);
            }
            bool rebound = false;
            {
                const std::lock_guard lock(mutex);
                if (p->stage == Stage::Bound) c.proxy_gpu_bytes -= p->bytes;
                hold(-static_cast<std::int64_t>(p->held));
                // a newer set of the chunk under the same key, bound by finish_proxies before this step, owns the renderer's set now
                for (const auto& [other, set] : proxy_sets) rebound = rebound || (set->key == p->key && set->stage == Stage::Bound);
            }
            if (p->stage == Stage::Bound && !rebound) renderer.remove_streamed_hlod_set(p->key);
        }
        for (const std::uint64_t id : queue) {
            ProxySet* p = nullptr;
            {
                const std::lock_guard lock(mutex);
                const auto it = proxy_sets.find(id);
                if (it != proxy_sets.end() && !is_bound(it->second->stage)) p = it->second.get();
                if (p != nullptr && !p->arrived()) break;
            }
            if (p == nullptr) continue;
            if (!upload_proxies(*p, spent)) break;
            const std::lock_guard lock(mutex);
            std::erase(proxy_queue, id);
        }
    }

    // The reader, before its first read. False: they did not open and the thread ends.
    [[nodiscard]] bool open_beside() {
        for (;;) {
            Databases d;
            std::string why;
            scene::Project from;
            const bool ok = from.open(folder, why) && open_databases(from, d, why);
            if (g_hold_index_first.load(std::memory_order_relaxed)) park_index();
            const std::lock_guard lock(mutex);
            if (std::exchange(reopen, false) && !stop) continue;  // what it read may be from before the change
            if (ok) {
                project = std::move(d.project);
                db = std::move(d.reader);
                if (ImpostorsBeside* maker = renderer.impostors_beside(); maker != nullptr) maker->source(db);
                arrived = std::move(d);
            }
            beside_error = std::move(why);
            beside = ok ? Beside::Opened : Beside::OpenFailed;
            moved.notify_all();
            return ok;
        }
    }
    // A wait that needs the databases first; false: they did not open.
    [[nodiscard]] bool opened() {
        std::unique_lock lock(mutex);
        moved.wait(lock, [&] { return beside != Beside::Open; });
        return beside != Beside::OpenFailed;
    }

    [[nodiscard]] bool read_queued() const { return !reads.empty() || !awaited_reads.empty() || !nearest_reads.empty() || !held_reads.empty(); }

    // Under the mutex, for the asset a loader took: those behind it whose first files nobody asked for yet, itself among them.
    [[nodiscard]] std::vector<std::uint64_t> first_files_due(std::uint64_t id, LoaderThreads::Ahead most) {
        std::vector<std::uint64_t> due;
        if (const auto it = first_asked.find(id); it != first_asked.end()) {
            first_bytes -= it->second;
            first_asked.erase(it);
            if (first_bytes > most.bytes / 2 || first_asked.size() > most.reach() / 2) return due;
        } else {
            due.push_back(id);
        }
        if (!read_queued()) { first_asked.clear(); first_bytes = 0; }  // of ids nobody wanted any more
        for (const std::deque<std::uint64_t>* q : {&held_reads, &nearest_reads, &awaited_reads, &reads})
            for (const std::uint64_t next : *q) {
                if (due.size() >= most.reach()) return due;
                if (!first_asked.contains(next)) due.push_back(next);
            }
        return due;
    }
    // One at a time: a build's packs hold together what a scene reads together (platform::read_ahead_files).
    void ask_first_files(const assets::Database& source, std::uint64_t id, const std::vector<std::uint64_t>& due, LoaderThreads::Ahead most) {
        std::vector<std::string> files;
        std::unordered_set<std::string> seen;
        for (const std::uint64_t next : due) {
            std::shared_ptr<const assets::AssetRecord> rec = source.find(assets::AssetId{next});
            if (rec == nullptr) rec = source.find_subasset_owner(assets::AssetId{next});
            std::string file = rec != nullptr && !heads.contains(next) ? source.checked_file(rec->path) : std::string();
            files.push_back(seen.insert(file).second ? std::move(file) : std::string());  // the meshes of a model come from one file
        }
        std::vector<std::uint64_t> asked(files.size());
        const std::uint64_t before = [&] { const std::lock_guard lock(mutex); return std::min(first_bytes, most.bytes); }();
        const std::size_t through = LoaderThreads::ask(files, {most.bytes - before, most.files}, asked);
        const std::lock_guard lock(mutex);
        asking_first = false;
        for (std::size_t i = 0; i < through; ++i) if (due[i] != id && first_asked.emplace(due[i], asked[i]).second) first_bytes += asked[i];
    }

    // Under the mutex, with a read queued: the next id, what was asked for and what the renderer waits for in turn, a document's first
    // part before both. An id can stand in two queues; the reader passes one that is not queued any more.
    std::uint64_t next_read() {
        std::deque<std::uint64_t>& awaited = nearest_reads.empty() ? awaited_reads : nearest_reads;
        const bool of_held = !held_reads.empty() && ((hurrying == 0 && !first_part_next()) || (reads.empty() && awaited.empty()));
        if (!of_held) awaited_turn = !awaited.empty() && (reads.empty() || (hurrying == 0 && first_parts == 0 && !awaited_turn));
        std::deque<std::uint64_t>& from = of_held ? held_reads : awaited_turn ? awaited : reads;
        const std::uint64_t id = from.front();
        from.pop_front();
        return id;
    }

    // Under the mutex: a loader lets go of what it took, which another may take at once.
    void back_to_queue(Entry& e) {
        --reading;
        parts_in_hand.erase(e.part_turn);
        e.stage = Stage::Queued;
    }

    // For an asset a loader took: its model file would push out a held one that others in the queues are read from. Those come first.
    [[nodiscard]] bool put_after_held(Entry& e, const assets::Database& source) {
        if (e.kind == Kind::ExtraDoc || kept_models.holds(e.id)) return false;
        const assets::AssetId id{e.id};
        auto record = source.find(id);
        if (record == nullptr) record = source.find_subasset_owner(id);
        // another loader may ask before this one's read begins
        if (record == nullptr || (record->kind == assets::Kind::Model ? kept_models.expect_if_fits(*record) : kept_models.fits(*record))) return false;
        const std::vector<std::uint64_t> held = kept_models.assets();
        const std::lock_guard lock(mutex);
        files_in_turn = true;
        if (hurrying != 0) return false;
        const std::size_t before = held_reads.size();
        for (const std::uint64_t asset : held)
            if (const Entry* w = entry_of(asset); w != nullptr && w->stage == Stage::Queued && (w->refs != 0 || w->scene_owned)) held_reads.push_back(asset);
        if (held_reads.size() == before) {
            if (reading < 2) return false;  // nobody else reads: what is held goes
            room_waits.push_back(e.id);
            back_to_queue(e);
            return true;
        }
        held_reads.push_back(e.id);
        back_to_queue(e);
        return true;
    }

    // What the renderer waits for near its camera is read before the rest (manual 15, "Assets code names").
    void take_order() {
        std::vector<std::uint64_t> ids;
        if (!renderer.awaited_order(order_seen, ids)) return;
        const std::lock_guard lock(mutex);
        nearest_reads.assign(ids.begin(), ids.end());
    }

    // Where a test holds the reads, outside the lock.
    void park_read() {
        const auto parked = [] { return g_hold_reads.load(std::memory_order_relaxed) || platform::monotonic_ns() < g_hold_reads_until_ns.load(std::memory_order_relaxed); };
        if (!parked()) return;
        {
            const std::lock_guard lock(mutex);
            ++c.reads_held;
        }
        while (parked() && !stopping.load(std::memory_order_relaxed)) platform::sleep_ns(1'000'000);
    }

    // Where a test makes the opening of a changed index take longer: outside the lock, as the opening is.
    void park_index() {
        const std::int64_t ns = g_hold_index_ns.load(std::memory_order_relaxed);
        if (ns <= 0) return;
        g_index_opens_held.fetch_add(1, std::memory_order_relaxed);
        g_index_opens_wait.fetch_add(1, std::memory_order_relaxed);
        const std::int64_t opens_at = platform::monotonic_ns() + ns;
        const auto held = [this] { return g_hold_index_ns.load(std::memory_order_relaxed) > 0 && (g_hold_index_ending.load(std::memory_order_relaxed) || !stopping.load(std::memory_order_relaxed)); };
        while (platform::monotonic_ns() < opens_at && held()) platform::sleep_ns(1'000'000);
        g_index_opens_wait.fetch_sub(1, std::memory_order_relaxed);
    }

    // One asset on its way from the queue to its parts, in a loader's hand.
    struct Read {
        Entry* e = nullptr;
        std::shared_ptr<assets::Database> source;
        std::string profile;
        std::map<std::string, int, std::less<>> keywords;
        std::vector<std::uint64_t> first_files;
        LoaderThreads::Ahead ahead;
        bool world_material = false;
        std::uint64_t model = 0;  // the record whose file it reads first: `model_waits` has a row for it
        LoaderThreads::Coming coming;  // the asset's, once it is read
    };

    // Under the mutex: whether an asset may be read now. Without room for more, one goes when nothing else is read or on its way.
    [[nodiscard]] bool read_due() const {
        if (stop || heading || !head_requests.empty() || !read_queued()) return false;
        if (hurrying != 0 || first_part_next() || (uploads.empty() && reading == 0 && to_decode.empty())) return true;
        return space.look(0) != LoadRoom::Answer::Full;
    }
    // Under the mutex: how many more loaders shall read; each counts as sent already.
    [[nodiscard]] std::size_t send_readers() {
        if (!read_due()) return 0;
        const std::size_t queued = held_reads.size() + nearest_reads.size() + awaited_reads.size() + reads.size();
        const std::size_t most = std::min(std::max<std::size_t>(1, loaders.width()), queued);
        const std::size_t more = most > readers ? most - readers : 0;
        readers += more;
        loads += more;
        return more;
    }
    // Outside the mutex. A reader stands behind the parts that are queued: what is read already is finished before more is read.
    void run_readers(std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const auto turn = std::make_shared<LoaderThreads::Coming>(loaders);
            turn->begin();
            loaders.run(&readers, [this, turn](LoadUploads::Batch*, LoadUploads::Wait) { read_turn(*turn); });
            if (hurried_now.load(std::memory_order_relaxed)) loaders.first(&readers);
        }
    }

    // Under the mutex: the next asset to read, false when none is due.
    [[nodiscard]] bool take_read(Read& r) {
        while (read_due()) {
            const std::uint64_t id = next_read();
            const auto it = entries.find(id);
            if (it == entries.end() || it->second->stage != Stage::Queued) continue;
            if (it->second->refs == 0 && !it->second->scene_owned) { forget(it); continue; }
            r.e = it->second.get();
            r.e->stage = Stage::Reading;
            if (!r.e->scene_owned && r.e->refs == r.e->chunk_refs) r.e->gathers = r.e->coming.of();
            if (packed && !asking_first) r.first_files = first_files_due(id, r.ahead);
            asking_first = asking_first || !r.first_files.empty();
            r.world_material = world_materials.contains(id);
            // the frame takes a new index over in its next poll: what an edit names may be new in it
            const bool ahead = arrived_index != nullptr;
            r.e->generation = generation + (ahead ? 1 : 0);
            r.e->alone = r.e->alone || ahead;
            r.source = ahead ? arrived_index : db;
            r.profile = texture_profile;
            r.keywords = global_keywords;
            if (r.e->document != 0) parts_in_hand.insert(r.e->part_turn = ++parts_taken);
            ++reading;
            return true;
        }
        return false;
    }

    // Whether another loader reads the model file this asset comes from: the asset waits for it beside the queue, no loader does.
    [[nodiscard]] bool wait_for_model(Read& r) {
        if (r.e->kind == Kind::ExtraDoc || kept_models.holds(r.e->id)) return false;
        const assets::AssetId id{r.e->id};
        auto record = r.source->find(id);
        if (record == nullptr) record = r.source->find_subasset_owner(id);
        if (record == nullptr || record->kind != assets::Kind::Model) return false;
        const std::lock_guard lock(mutex);
        const auto [at, first] = model_waits.try_emplace(record->id.value);
        if (first) { r.model = record->id.value; kept_models.expect(*record); return false; }
        if (hurrying != 0) return false;
        at->second.push_back(r.e->id);
        back_to_queue(*r.e);
        return true;
    }

    // Whether it is a material's document: short, and it names pictures.
    [[nodiscard]] static bool names_pictures(const assets::Database& source, std::uint64_t id) {
        const auto rec = source.find(assets::AssetId{id});
        return rec != nullptr && rec->kind == assets::Kind::Document && rec->path.ends_with(".material.json");
    }

    // A loader's turn at the queue: one asset, read and handed on. It comes again, behind the parts queued by then, while more are due.
    void read_turn(LoaderThreads::Coming& turn) {
        if (space.look(0) == LoadRoom::Answer::Ask) space.ask(0);
        LoaderThreads::Coming coming;
        for (;;) {
            Read r;
            r.ahead = loaders.ahead();
            {
                const std::lock_guard lock(mutex);
                if (!take_read(r)) break;
            }
            park_read();
            if (!r.first_files.empty()) ask_first_files(*r.source, r.e->id, r.first_files, r.ahead);
            const bool passed = put_after_held(*r.e, *r.source) || wait_for_model(r);
            if (passed) continue;
            if (names_pictures(*r.source, r.e->id)) r.e->coming.begin();
            else r.e->coming.end();
            turn.end();
            read_one(r);
            coming = std::move(r.coming);
            {
                const std::lock_guard lock(mutex);
                --reading;
                held_reads.insert(held_reads.end(), room_waits.begin(), room_waits.end());
                room_waits.clear();
                if (r.model != 0) kept_models.arrived(r.model);
                if (r.model != 0)
                    if (const auto waits = model_waits.extract(r.model); !waits.empty()) held_reads.insert(held_reads.end(), waits.mapped().begin(), waits.mapped().end());
            }
            moved.notify_all();
            break;
        }
        std::size_t more = 0;
        const bool lanes = loaders.width() != 0;
        {
            const std::lock_guard lock(mutex);
            --readers;
            if (lanes) more = send_readers();
        }
        run_readers(more);
        coming.end();  // after the next turn stands in the queue, which counts from then on
        {
            const std::lock_guard lock(mutex);
            --loads;
            moved.notify_all();
            wake.notify_one();
        }
    }

    void read_one(Read& r) {
        Entry* const e = r.e;
        const std::shared_ptr<assets::Database>& d = r.source;
        bool ok = false, synchronous = false;
        {
            JAGE_PROFILE_ZONE("stream.assets.read", "renderer");
            const assets::KeepModels keep(kept_models);
            const assets::AssetId id{e->id};
            if (r.world_material && !d->find(id) && !d->find_subasset_owner(id)) {
                if ([&] { const std::lock_guard lock(mutex); return warned_materials.insert(id.value).second; }()) {
                    d->report_missing(id, assets::AssetRequester::component_field("", "streamed", "MeshRenderer", "material"));
                    core::emit(core::Severity::Warning, "renderer", "streamed world: unknown material " + id.str() + ", using the default Lit material");
                }
                e->kind = Kind::DefaultMaterial;
                ok = synchronous = true;
            } else {
                ok = read(*e, *d, r.profile, r.keywords, synchronous);
                r.coming = std::move(e->coming);  // what follows hands the asset to others
                if (ok && synchronous && e->kind != Kind::DefaultMaterial) {
                    d->report_missing(id, assets::AssetRequester::component_field("", "streamed", "MeshRenderer", "material"));
                    e->expected = d->expected_path(id);
                }
            }
        }
        const bool held = (!ok || e->kind == Kind::Foreign) && renderer.asset_bound_now(e->id);
        // a changed sky's tables are the frames' to ask, one build at a time
        if (ok && e->kind == Kind::Skybox && !renderer.asset_bound_now(e->id)) prefetch_physical_sky(e->skybox);
        if (ok && e->kind == Kind::Material) e->material_content = material_content(e->material);
        if (ok && e->kind == Kind::GraphMaterial && e->prepared_graph.source) e->material_content = material_content(RuntimeMaterial(e->prepared_graph.source, e->prepared_graph.material));
        std::vector<std::uint64_t> completed_groups;
        std::vector<std::pair<std::uint64_t, bool>> ended;
        bool decode_now = false;
        {
            const std::lock_guard lock(mutex);
            if (e->refs == 0 && !e->scene_owned) {
                parts_in_hand.erase(e->part_turn);
                forget(entries.find(e->id));
                return;
            }
            e->need_skin = e->need_skin || e->skin_ok;
            if (ok && e->kind == Kind::GraphMaterial && e->prepared_graph.ok && e->prepared_graph.source)
                graph_schemas.emplace_back(e->prepared_graph.source, e->prepared_graph.graph_reference);
            if (ok && e->waits_for_other) {
                e->stage = Stage::Decoding;
                e->light = e->decoded = e->begun = true;
                to_upload(*e);
            } else if (!ok) {
                e->stage = Stage::Failed;
                e->claim.reset();
                ++c.failed;
                complete_prefab_groups_locked(*e, completed_groups);
                end_awaited(*e, ended, false, held);
            } else if (e->kind == Kind::Foreign) {
                e->stage = Stage::Bound;
                ++c.foreign;
                complete_prefab_groups_locked(*e, completed_groups);
                end_awaited(*e, ended, true, held);
            } else if (synchronous) {
                e->stage = Stage::Synchronous;
                e->decoded = e->begun = true;
                to_upload(*e);
            } else {
                decode_now = true;
            }
            if (!decode_now) parts_in_hand.erase(e->part_turn);
            if (e->stale && (e->stage == Stage::Bound || e->stage == Stage::Failed)) renew(e->id);
        }
        if (decode_now) {
            // still Reading: submitted outside the lock, since without a job pool the decode runs here and takes it
            e->light = loaders.uploads() != nullptr && made_by_loaders(*e);
            e->reservation = e->light ? 0 : reserve_decode(*e);
            if (e->light) start_decode(*e, d);
            else {
                const std::lock_guard lock(mutex);
                if (stop) r.coming.end();  // nobody decodes it any more
                to_decode.push_back({e, d, std::move(r.coming)});
            }
        }
        for (const std::uint64_t gid : completed_groups) renderer.bound_entity_group(gid);
        tell(ended);
        if (!kept_models.empty()) {
            const bool aliases = d->manifest_snapshot()->has_aliases();
            assets::KeptModels::Models done_models;  // freed after the lock
            const std::lock_guard lock(mutex);
            done_models = models_bound(aliases);
            if (kept_models.empty() && !short_of_memory) files_in_turn = false;
        }
    }

    void start_decode(Entry& e, const std::shared_ptr<assets::Database>& source) {
        e.pooled = hurried_now.load(std::memory_order_relaxed);
        decode(e, source);
        const std::lock_guard lock(mutex);
        e.stage = Stage::Decoding;
        to_upload(e);
    }

    // Under the mutex. Documents' parts stand there in the order they were taken, whichever was read first.
    void to_upload(Entry& e) {
        const auto after = e.document == 0 ? uploads.end() : std::ranges::find_if(uploads, [&e](const Entry* o) { return o->document != 0 && o->part_turn > e.part_turn; });
        uploads.insert(after, &e);
        parts_in_hand.erase(e.part_turn);
    }

    // Under the mutex: a material may sample a camera target of a document asked for with it.
    [[nodiscard]] bool waits_for_targets(const Entry& e) const {
        return first_parts != 0 && (e.awaited || !e.scene_loads.empty()) && (e.kind == Kind::Material || e.kind == Kind::GraphMaterial);
    }

    [[nodiscard]] std::deque<Decode>::iterator next_decode() {
        if (to_decode.empty() || hurrying != 0 || uploads.empty() || space.look(to_decode.front().e->reservation) != LoadRoom::Answer::Full)
            return to_decode.begin();
        // If every upload waits for a document, only its oldest part can free room.
        if (parts_in_hand.empty()) return to_decode.end();
        const auto turn = *parts_in_hand.begin();
        for (const Entry* e : uploads) if (e->part_turn <= turn && !waits_for_targets(*e)) return to_decode.end();
        return std::ranges::find_if(to_decode, [turn](const Decode& d) { return d.e->part_turn == turn; });
    }

    // The heads of the meshes and groups that came with what is queued now: what is read after knows them.
    void read_heads(std::unique_lock<std::mutex>& lock) {
        heading = true;
        std::vector<HeadRequest> requests;
        requests.swap(head_requests);
        const bool ahead = arrived_index != nullptr;
        const std::uint64_t of = generation + (ahead ? 1 : 0);
        const std::shared_ptr<assets::Database> source = ahead ? arrived_index : db;
        lock.unlock();
        {
            const assets::KeepModels keep(kept_models);
            heads.read(*source, of, requests);
        }
        for (const auto& request : requests) {
            if (!request.groups || request.groups->independent.empty()) continue;
            if (const auto bind = request.scene.lock()) {
                auto plan = std::make_shared<LoadSet>(heads.plan(*request.groups));
                const std::lock_guard held(mutex);
                bind->set = std::move(plan);
                for (const auto id : bind->ids) if (auto* entry = entry_of(id)) request_detail(*entry, *bind->set);
            }
        }
        lock.lock();
        heading = false;
    }

    // The project's files as `watch_project` follows them.
    struct ProjectWatch {
        std::unique_ptr<assets::Database> files;
        platform::FileInfo index{};
        std::int64_t due_ns = 0;
    };
    // The reader's, outside the mutex: whether an index lies there that was not read yet. Looking takes a fifth of the time at most.
    [[nodiscard]] static bool look_for_changes(ProjectWatch& w, const scene::Project& of) {
        constexpr std::int64_t kLeastPauseNs = 250'000'000;
        const std::int64_t began = platform::monotonic_ns();
        if (w.files == nullptr) {
            w.files = std::make_unique<assets::Database>(of.resolved_root());
            if (!w.files->open()) w.files.reset();
        }
        bool fresh = false;
        if (w.files != nullptr) {
            // an editor with the project open imports for everybody: its index is read, nothing is written beside it
            platform::FileLock owner;
            bool busy = false;
            const bool imports = owner.acquire(platform::join(w.files->cache_dir(), "editor.lock"), &busy) || !busy;
            if (imports && w.files->poll() != 0 && !w.files->save_index()) core::emit(core::Severity::Warning, "assets", "the index of the changed assets was not written");
            for (const assets::ChangeEvent& e : w.files->take_events()) {
                if (e.type != assets::ChangeEvent::Failed) continue;
                const auto r = w.files->find(e.id);
                core::emit(core::Severity::Warning, "assets", "import failed: " + e.path + (r != nullptr && !r->error.empty() ? ": " + r->error : std::string()));
            }
            platform::FileInfo now{};
            if (platform::stat(platform::join(w.files->cache_dir(), "index.json"), now)) {
                fresh = now.modified_ns != w.index.modified_ns || now.changed_ns != w.index.changed_ns || now.size != w.index.size;
                w.index = now;
            }
        }
        const std::int64_t ended = platform::monotonic_ns();
        w.due_ns = ended + std::max(kLeastPauseNs, 4 * (ended - began));
        return fresh;
    }

    // Hands the queue to the loaders and does what none of them may: plans, a changed index, what is freed, decodes that wait for room.
    static void reader_main(void* arg) {
        Impl& m = *static_cast<Impl*>(arg);
        platform::set_current_thread_name("jage-stream-assets");
        struct Ended {
            std::atomic<bool>& flag;
            ~Ended() { flag.store(true, std::memory_order_release); }
        } const reader_end{m.reader_ended};
        bool opens = false;
        {
            const std::lock_guard lock(m.mutex);
            opens = m.beside == Beside::Open;
        }
        if (opens && !m.open_beside()) return;
        {
            const bool packs = !platform::read_only_root(m.folder).empty();
            const std::lock_guard lock(m.mutex);
            m.packed = packs;
        }
        ProjectWatch watch;
        for (;;) {
            std::shared_ptr<assets::Database> d;
            assets::KeptModels::Models done_models;  // freed after the lock, as `d`
            Decode next;
            std::size_t more = 0;
            {
                std::unique_lock lock(m.mutex);
                const auto has_work = [&] {
                    if (m.stop || !m.plans.empty() || !m.retired.empty() || m.beside == Beside::Refresh || m.models_done() || m.next_decode() != m.to_decode.end()) return true;
                    if (!m.head_requests.empty() && m.read_queued()) return true;
                    for (Decode& held : m.to_decode) held.coming.rest();  // it waits for room, which a picture that is queued may have to give
                    return (more = m.send_readers()) != 0;
                };
                bool work = false;
                while (!(work = has_work()) && !(m.watches && platform::monotonic_ns() >= watch.due_ns)) {
                    if (m.watches) m.wake.wait_for(lock, std::chrono::nanoseconds(std::max<std::int64_t>(1, watch.due_ns - platform::monotonic_ns())));
                    else m.wake.wait(lock);
                }
                if (m.stop) return;
                if (more != 0) {
                    lock.unlock();
                    m.run_readers(more);
                    continue;
                }
                if (!work) {
                    lock.unlock();
                    const bool fresh = look_for_changes(watch, *m.project);
                    lock.lock();
                    if (fresh && m.beside == Beside::None) m.beside = Beside::Refresh;
                    else if (fresh) watch.index = {};  // the next look finds it new again
                    continue;
                }
                if (!m.plans.empty()) {
                    auto job = std::move(m.plans.front());
                    m.plans.pop_front();
                    const auto current = [&] {
                        const auto it = m.planning.find(job->chunk);
                        return it != m.planning.end() && it->second == job;
                    };
                    if (!current()) continue;
                    lock.unlock();
                    auto set = job->request.groups->plan();
                    set.order(job->request.ids);
                    lock.lock();
                    if (current()) {
                        m.planning.erase(job->chunk);
                        m.admit(job->chunk, std::move(job->request), std::move(set));
                    }
                    m.moved.notify_all();
                    continue;
                }
                if (!m.retired.empty()) {
                    d = std::move(m.retired.back());
                    m.retired.pop_back();
                    continue;
                }
                if (m.models_done()) {
                    done_models = m.kept_models.take_all();
                    m.short_of_memory = false;
                    if (m.to_decode.empty() && m.uploads.empty()) m.files_in_turn = false;  // else levels are still to come
                    continue;
                }
                if (m.beside == Beside::Refresh) {
                    m.beside = Beside::Refreshing;
                    const std::shared_ptr<assets::Database> old = m.db;
                    lock.unlock();
                    m.park_index();
                    auto fresh = std::make_shared<assets::Database>(m.project->resolved_root());
                    const bool ok = fresh->open();
                    Changes changes = ok ? changes_between(old.get(), *fresh) : Changes{};
                    std::unique_ptr<assets::Database> callers;
                    std::shared_ptr<const GraphGuidMap> guids;
                    if (ok) m.open_callers(callers, guids);
                    lock.lock();
                    // changed again meanwhile: what this index has shows first, so imports that follow each other hold nothing back
                    m.refresh_again = ok && m.beside == Beside::Refresh;
                    if (!ok && m.beside == Beside::Refresh) { lock.unlock(); continue; }
                    m.arrived_changes = std::move(changes);
                    m.arrived.callers = std::move(callers);
                    m.arrived.guids = std::move(guids);
                    m.arrived_index = ok ? std::move(fresh) : nullptr;
                    m.beside = ok ? Beside::Refreshed : Beside::RefreshFailed;
                    continue;
                }
                if (const auto due = m.next_decode(); due != m.to_decode.end()) {
                    const std::uint64_t bytes = due->e->reservation;
                    if (m.hurrying == 0 && !m.uploads.empty() && m.space.look(bytes) == LoadRoom::Answer::Ask) {
                        lock.unlock();
                        m.space.ask(bytes);
                        continue;
                    }
                    next = std::move(*due);
                    m.to_decode.erase(due);
                    m.reserved += bytes;
                    m.space.add(bytes);
                } else {
                    m.read_heads(lock);
                    continue;
                }
            }
            m.start_decode(*next.e, next.source);
            m.moved.notify_all();
        }
    }

    // Whether the store holds the texels of the file `t` names as it is now: the upload takes them from there, nothing is read.
    [[nodiscard]] bool held_by_store(const Entry& e, Texture& t) {
        if (e.alone || e.extra != nullptr || t.gone) return false;
        if (!renderer.textures().holds(t.key, t.spec.min_channels, t.store_key) || outdated(e, t.store_key, t.path)) { t.store_key.clear(); return false; }
        const std::lock_guard lock(mutex);
        ++c.textures_shared;
        return true;
    }

    // `t`'s texels from the one read of `content`: `read` runs unless it did for another material, here or on another loader's thread.
    template <class Read> void share_read(const Entry& e, Texture& t, const std::string& content, const Read& read) {
        const auto make = [&] {
            auto read = std::make_shared<TextureRead>(renderer.textures(), prepared, t.key, t.property, t.spec, t.import);
            read->own = e.alone;
            return read;
        };
        if (e.alone || e.extra != nullptr) {
            t.read = make();
            t.first = true;
        } else {
            t.read = renderer.textures().reads().ask(t.key + "\n" + content, t.first, make);
            // the upload may have put it into the store since the reader looked there
            if (t.first && held_by_store(e, t)) { t.read.reset(); t.first = false; return; }
        }
        std::call_once(t.read->read_once, [&] {
            TextureRead& r = *t.read;
            read(r);
            r.to_load = r.is_texture_file ? loaders.uploads() != nullptr : (r.cached || r.has_blob || r.has_plan || r.model != nullptr || r.decoded || !r.file.empty());
            r.reserve = texture_reserve(r);
            r.count(r.is_texture_file ? r.texture_file.rgba8.size() : r.has_blob ? blob_bytes(r.blob) : r.file.size() + r.image.pixels.size());
        });
        const std::lock_guard lock(mutex);
        ++(t.first ? c.textures_read : c.textures_shared);
    }

    static constexpr std::uint64_t kAlone = std::uint64_t{1} << 58;  // of a decode nobody can size: it goes when nothing else is on its way
    // What decoding `r` holds at most, from the header of its file.
    static std::uint64_t texture_reserve(const TextureRead& r) {
        if (r.has_blob) return blob_bytes(r.blob);
        if (r.is_texture_file) return r.texture_file.rgba8.size();
        if (!r.to_load || r.cached) return r.has_plan ? r.plan.work_bytes : 0;
        if (r.has_plan && r.plan.work_bytes != 0) return r.plan.work_bytes;
        assets::ImageHeader h;
        if (r.decoded) h = {r.image.width, r.image.height, r.image.format};
        else if (!assets::read_image_header(r.file, h)) return kAlone;
        const std::uint64_t pixel = h.format == assets::PixelFormat::RGBA8 ? 4 : h.format == assets::PixelFormat::RGBA16 ? 8 : 16;
        std::uint64_t bytes = 0;
        for (;;) {
            if (h.width > kAlone / pixel / std::max(1u, h.height)) return kAlone;
            bytes += pixel * h.width * h.height;
            if (h.width <= 1 && h.height <= 1) return std::min(bytes, kAlone);
            h.width = std::max(1u, h.width / 2);
            h.height = std::max(1u, h.height / 2);
        }
    }

    static bool read_derived(const assets::DerivationCache& cache, const core::Sha256& key, TextureRead& r) {
        std::vector<std::uint8_t> bytes;
        r.has_blob = r.from_cache = cache.read(key, bytes) && assets::deserialize_texture(bytes, r.blob) && valid_derived_2d_blob(r.blob);
        return r.has_blob;
    }

    // What a texture decoded from its source is made of: the files, their import settings and the form the slot reads.
    static std::string source_content(const assets::Database& source, const assets::Manifest& manifest, const Texture& t, const std::string& image) {
        std::string out = "source";
        for (const std::string& path : {t.path, image})
            if (const auto rec = path.empty() ? nullptr : source.find_path(path); rec != nullptr) out += "\n" + assets::pixels_hash(*rec).hex();
        const assets::ManifestEntry* entry = manifest.find_path(t.path);
        if (entry != nullptr) out += "\n" + core::json::write_line(entry->settings);
        return out + "\n" + std::string(assets::role_name(t.spec.role)) + (t.spec.srgb ? " srgb" : " linear") + (t.spec.rgb_normal ? " xyz" : "") + (t.spec.narrow_height ? " narrow" : "");
    }

    // A volume's or a cube's texels for `t`; false when its file does not read.
    bool read_texture_file(const assets::Database& source, const Entry& e, Texture& t) {
        if (held_by_store(e, t)) return true;
        const auto rec = source.find_path(t.path);
        share_read(e, t, "file" + (rec != nullptr ? "\n" + rec->content_hash.hex() : std::string()), [&](TextureRead& r) {
            r.is_texture_file = load_texture_file(source.checked_file(t.path), r.texture_file);
        });
        return t.read == nullptr || t.read->is_texture_file;
    }

    // On a reader's thread: a texture from the built table, the derivation cache or its source file, unless the store or another read has it.
    void prepare_texture_read(assets::Database& source, const assets::Manifest& manifest, const assets::TextureTableView& table_view, std::string_view profile,
                              std::string_view material_label, const std::shared_ptr<const assets::Model>& held_model, const Entry& e, Texture& t, bool from_material = true) {
        if (assets::Image image; unity_builtin_texture(t.key, image)) {
            if (!held_by_store(e, t)) share_read(e, t, "built-in", [&](TextureRead& r) { r.image = std::move(image); r.decoded = true; });
            return;
        }
        const bool is_model_ref = t.key.find('#') != std::string::npos;
        std::string model_image;
        assets::ModelTextureRole model_role = assets::ModelTextureRole::Color;
        if (!is_model_ref) t.path = resolve_manifest_path(manifest, t.key);
        else if (!assets::parse_model_texture_reference(t.key, t.path, model_role, model_image)) t.path.clear();
        t.gone = t.path.empty() || source.find_path(t.path) == nullptr;  // the manifest keeps the entry of a file that is gone
        if (held_by_store(e, t)) return;
        if (t.path.ends_with(".texture")) {
            assets::TextureFile head;
            std::string error;
            if (assets::read_texture_file_header(source.checked_file(t.path), head, error) && head.packed()) {
                (void)read_texture_file(source, e, t);
                return;
            }
        }
        const bool built = table_view.state == assets::TextureTableState::Ready && table_view.table != nullptr;
        const std::string_view effective = built ? std::string_view(table_view.table->profile) : (profile.empty() ? std::string_view(kBindTextureProfile) : profile);
        const auto built_entry = [&](TextureRead& r, const core::Sha256& key, std::string missing) {
            r.cached = true;
            r.cache_key = key;
            r.unread = std::move(missing);
        };
        const auto refuse = [&](const std::string& why) { share_read(e, t, "refused\n" + why, [&](TextureRead& r) { r.pack_error = why; }); };
        const auto read_source = [&](TextureRead& r) {
            if (is_model_ref) {
                r.missing = true;
                if (t.path.empty()) return;
                r.model_path = t.path;
                r.model_image = model_image;
                r.model_role = model_role;
                if (const std::string file = assets::model_texture_file(source, t.key); !file.empty()) r.model_file = source.checked_file(file);
                if (r.model_file.empty() && !model_image.starts_with("embedded:")) return;
                r.assets_dir = source.assets_dir();
                r.model = held_model;
                if (const auto rec = r.model == nullptr ? source.find_path(t.path) : nullptr; rec != nullptr) {
                    std::string merr;
                    r.model = assets::read_model_cached(*rec, merr);
                }
                r.missing = r.model == nullptr;
                return;
            }
            r.missing = t.path.empty() || !platform::read_file(source.checked_file(t.path), r.file);
            if (r.missing) return;
            const assets::ManifestEntry* me = manifest.find_path(t.path);
            std::string serr, ierr;
            assets::PixelSettings pixels;
            if (me != nullptr) (void)assets::parse_pixel_settings(t.path, me->settings, pixels, serr);
            if (pixels.alpha == assets::AlphaSource::Input && !assets::pixels_composed(t.path, pixels)) return;
            r.decoded = assets::decode_texture_pixels(source.checked_file(t.path), r.file, pixels, r.image, ierr);
            if (!r.decoded) core::emit(core::Severity::Warning, "renderer", "texture assets/" + t.path + ": " + ierr);
            r.file.clear();
        };
        DerivedTexturePlan plan;
        bool planned = false;
        if (built) {
            if (is_model_ref) {
                const auto mit = table_view.table->model_textures.find(t.path);
                if (!t.path.empty() && mit != table_view.table->model_textures.end()) {
                    const auto sit = mit->second.find(std::string(assets::model_texture_role_name(model_role)) + ":" + model_image);
                    if (sit != mit->second.end()) {
                        share_read(e, t, sit->second.hex(), [&](TextureRead& r) {
                            built_entry(r, sit->second, "built pack missing or corrupt derived model texture " + t.key + " (key " + sit->second.hex() + ")");
                        });
                        return;
                    }
                }
            } else {
                const std::string& path = t.path;
                const auto tit = !path.empty() ? table_view.table->textures.find(path) : table_view.table->textures.end();
                if (tit != table_view.table->textures.end()) {
                    const TextureBinding bind = texture_binding(t.spec);
                    const bool in_pack = plan_derived_texture(source, t.key, bind.role, t.spec.srgb, plan, bind.rgb_normal, effective);
                    const assets::TextureTableEntry& entry = tit->second;
                    if (const auto key = in_pack ? plan.packed_key(entry) : std::nullopt) {
                        share_read(e, t, key->hex(), [&](TextureRead& r) {
                            built_entry(r, *key, "built pack missing or corrupt derived texture for " + path + " (key " + key->hex() + ")");
                        });
                        return;
                    }
                    const std::string form = std::string(assets::role_name(bind.role)) + (t.spec.srgb ? ", sRGB" : ", linear");
                    if (!entry.source) {
                        if (!from_material && entry.has_by_path) {
                            share_read(e, t, entry.by_path.hex(), [&](TextureRead& r) {
                                built_entry(r, entry.by_path, "built pack missing or corrupt derived texture for " + path + " (key " + entry.by_path.hex() + ")");
                            });
                            return;
                        }
                        refuse(!from_material
                            ? "texture assets/" + path + ": load by path refused because the build omitted its by-path derivation (material forms only, no source); set build.textures_by_path in the build profile (\"all\" or a folder) or pass --textures-by-path"
                            : "texture assets/" + path + ": the build derived it in no form this binding reads (" + form + ") and shipped no source");
                        return;
                    }
                    if (in_pack) core::emit(core::Severity::Error, "renderer", "texture assets/" + path + ": the build derived it in no form this binding reads (" + form + "), its shipped source is decoded");
                }
            }
        } else if (table_view.state == assets::TextureTableState::Broken) {
            // as the scene bind: only a texture whose source the pack lacks fails, a shipped source decodes
            if (!is_model_ref && (t.path.empty() || !platform::exists(source.checked_file(t.path)))) {
                refuse("texture assets/" + t.path + ": " + table_view.error);
                return;
            }
        } else {
            const TextureBinding bind = texture_binding(t.spec);
            planned = plan_derived_texture(source, t.key, bind.role, t.spec.srgb, plan, bind.rgb_normal, effective);
        }
        share_read(e, t, planned ? plan.key.hex() : source_content(source, manifest, t, is_model_ref ? assets::model_texture_file(source, t.key) : std::string()), [&](TextureRead& r) {
            const bool derives = planned && !source.derivations().read_only();
            if (planned && (derives || (!e.alone && source.derivations().has(plan.key)))) {
                r.cached = true;
                r.cache_key = plan.key;
                r.has_plan = derives;
                if (derives) r.plan = std::move(plan);
                return;
            }
            // a cache nothing is written into: what it has not is asked of its server, then decoded from the source
            if (!planned || !read_derived(source.derivations(), plan.key, r)) read_source(r);
            else { r.cached = true; r.cache_key = plan.key; }
        });
        if (t.read != nullptr && t.read->missing) source.report_missing_reference(t.key, assets::AssetRequester::material_slot(material_label, t.property));
    }

    // A sink's texture as bind_texture_asset reads it, for the reader thread: its Texture goes to `e`, its id and reference to `owned`.
    void read_sink_texture(assets::Database& source, const assets::Manifest& manifest, const assets::TextureTableView& table_view, std::string_view profile,
                           std::string_view label, std::uint64_t id, bool linear, Entry& e, SinkTextures& owned) {
        PreparedExtraDoc& ex = *e.extra;
        if (id == 0 || core::is_script_local_id(id)) return;
        const auto rec = source.lookup(assets::AssetId{id}, nullptr, assets::AssetRequester::material_slot(label, "texture"));
        if (rec == nullptr) return;
        SinkTextures::Named& named = owned.textures.emplace_back(SinkTextures::Named{id, rec->path, true});
        Texture t;
        t.key = rec->path;
        t.property = "texture";
        const bool listed = std::any_of(e.textures.begin(), e.textures.end(), [&](const Texture& o) { return o.key == rec->path; });
        const HeldItem item{HeldKind::Texture, id};
        const assets::ManifestEntry* entry = manifest.find_path(rec->path);
        HeldFrom from{rec->path + "\n" + std::string(profile) + (linear ? "\nlinear\n" : "\ncolor\n") + (entry != nullptr ? core::json::write_line(entry->settings) : std::string()), {}, rec->path, true};
        if (const std::optional<HeldFrom> is = held_from(item, from.how)) {
            named.flat = is->flat;
            ex.passed.push_back(item);
            return;
        }
        from.files.add(source.checked_file(rec->path));
        assets::TextureFile head;
        std::string herr;
        if (rec->path.ends_with(".texture") && assets::read_texture_file_header(source.checked_file(rec->path), head, herr) && head.kind != assets::TextureFile::Kind::Texture2D) {
            named.flat = false;
            if (listed) return;
            t.path = rec->path;
            t.graph_slot_type = head.kind == assets::TextureFile::Kind::Texture3D ? shadergraph::PropertyType::Texture3D : shadergraph::PropertyType::Cubemap;
            from.flat = false;
            if (read_texture_file(source, e, t)) { e.textures.push_back(std::move(t)); ex.brought.emplace_back(item, std::move(from)); }
            return;
        }
        if (listed) return;
        ex.brought.emplace_back(item, std::move(from));
        t.has_import = read_texture_import(manifest, rec->path, t.import);
        const bool has = t.has_import;
        t.spec.srgb = has && t.import.srgb >= 0 ? t.import.srgb == 1 : !(linear || (has && t.import.normal_map));
        t.spec.role = has && t.import.normal_map ? assets::TextureRole::Normal : has ? t.import.role : linear ? assets::TextureRole::Mask : assets::TextureRole::Color;
        t.spec.rgb_normal = true;
        prepare_texture_read(source, manifest, table_view, profile, label, nullptr, e, t, false);
        e.textures.push_back(std::move(t));
    }

    // On a reader's thread: what `item` was read from, while a document brought it, the renderer holds it and nothing of it changed.
    [[nodiscard]] std::optional<HeldFrom> held_from(const HeldItem& item, std::string_view how) {
        std::optional<HeldFrom> from;
        {
            const std::lock_guard lock(mutex);
            if (const auto it = held_items.find(item); it != held_items.end() && !how.empty() && it->second.how == how) from = it->second;
        }
        if (from && !from->files.hold()) from.reset();
        return from;
    }

    // On the renderer's thread.
    [[nodiscard]] bool still_bound(const HeldItem& item, const HeldFrom& from) const {
        const auto& [kind, id] = item;
        switch (kind) {
            case HeldKind::Target: return renderer.render_texture_size(id)[0] != 0;
            case HeldKind::Cloth: return renderer.cloth_bound(id);
            case HeldKind::Volume: return renderer.volumes().profile(id) != nullptr;
            case HeldKind::Probe: return renderer.reflection_probe_bound(id);
            case HeldKind::Cookie: return renderer.light_cookie_bound(id);
            case HeldKind::LightProfile: return renderer.light_profile_bound(id);
            case HeldKind::Shape: return true;  // the sinks let none go
            case HeldKind::Impostor: return renderer.impostor_bound(id);
            case HeldKind::FarField: return renderer.has_hlod_proxies(from.store_key);
            case HeldKind::Texture: {
                std::string key;
                return (from.flat ? find_material_texture(renderer.textures(), from.store_key, 4, key) : renderer.textures().find(from.store_key)) != 0;
            }
        }
        return false;
    }

    // A document's part passed by what a release freed since: it reads that after all.
    [[nodiscard]] bool passed_freed(const Entry& e) {
        if (e.extra == nullptr || e.extra->passed.empty()) return false;
        const std::lock_guard lock(mutex);
        return std::any_of(e.extra->passed.begin(), e.extra->passed.end(), [this](const HeldItem& item) {
            const auto it = held_items.find(item);
            return it == held_items.end() || !still_bound(item, it->second);
        });
    }

    // Under the mutex: a part of an awaited document, for the reader.
    static std::unique_ptr<Entry> document_part(std::uint64_t id, DocumentPart part, std::shared_ptr<const AwaitedDocument> asked) {
        auto e = std::make_unique<Entry>();
        e->id = id;
        e->key = hex16(id);
        e->kind = Kind::ExtraDoc;
        e->holds_document = true;
        e->scene_owned = true;
        e->refs = 1;
        e->document = asked->serial;
        e->extra = std::make_unique<PreparedExtraDoc>();
        e->extra->doc = asked->document;
        e->extra->part = part;
        e->extra->asked = std::move(asked);
        return e;
    }

    // Decode jobs: a refused cube is never held, so every load reads it again; its file is named once for each import.
    void tell_refused_cube(std::string_view what, const std::string& path, assets::CubeMapping cube, const assets::Image& image, const std::string& why) {
        const std::pair seen{cube, core::xxh64(image.pixels.data(), image.pixels.size(), (std::uint64_t{image.width} << 32) | image.height)};
        {
            const std::lock_guard lock(mutex);
            const auto [at, first] = refused_cubes.try_emplace(path, seen);
            if (!first && at->second == seen) return;
            at->second = seen;
        }
        core::emit(core::Severity::Warning, "renderer", std::string(what) + " " + path + ": " + why);
    }

    // On a reader's thread: a volume profile and the files of its pictures; false when it does not read.
    static bool read_volume(Entry& e, assets::Database& source, const assets::Manifest& manifest, std::uint64_t id, std::string* why = nullptr, assets::ReadMarks* marks = nullptr) {
        const auto rec = source.find(assets::AssetId{id});
        const assets::ManifestEntry* entry = rec == nullptr ? manifest.find(assets::AssetId{id}) : nullptr;  // a profile no importer claims
        const std::string file = rec != nullptr ? rec->path : entry != nullptr ? entry->path : std::string();
        std::string text, error;
        core::json::Value v;
        core::json::ParseError perr;
        PreparedVolume pv;
        pv.profile_id = id;
        if (file.empty() || !platform::read_text(source.checked_file(file), text) || !core::json::parse(text, v, perr) || !pv.profile.from_json(v, error)) {
            if (why != nullptr) *why = !perr.message.empty() ? perr.message : error;
            return false;
        }
        for (const auto& [k, srgb] : {std::pair<std::string, bool>{pv.profile.settings.bloom.dirt_texture.value, true},
                                      std::pair<std::string, bool>{pv.profile.settings.color_lookup.texture.value, false},
                                      std::pair<std::string, bool>{pv.profile.settings.film_grain.texture.value, false}}) {
            if (k.empty()) continue;
            PreparedVolume::Tex vt;
            vt.key = k;
            vt.path = resolve_manifest_path(manifest, k);
            if (vt.path.empty()) continue;
            vt.srgb = srgb;
            vt.lut = k == pv.profile.settings.color_lookup.texture.value;
            vt.gone = source.find_path(vt.path) == nullptr;
            e.uses.emplace_back(k, vt.path);
            if (marks != nullptr) marks->add(source.checked_file(vt.path));
            (void)platform::read_file(source.checked_file(vt.path), vt.raw);
            pv.textures.push_back(std::move(vt));
        }
        e.extra->volumes.push_back(std::move(pv));
        return true;
    }

    // On a reader's thread: the file of a picture as a probe or a lamp reads it.
    static void read_part(Entry& e, assets::Database& source, const assets::Manifest& manifest, std::uint64_t id, Renderer::AssetPart part) {
        const auto rec = id != 0 && !core::is_script_local_id(id) ? source.find(assets::AssetId{id}) : nullptr;
        if (rec == nullptr) return;
        std::vector<std::uint8_t> raw;
        PreparedProbe pr;
        if (part == Renderer::kProbeCubePart) {
            if (const assets::ManifestEntry* me = manifest.find_path(rec->path))
                if (const core::json::Value* cm = me->settings.find("cube_mapping"); cm != nullptr && cm->type() == core::json::Type::String) (void)assets::parse_cube_mapping(cm->as_string(), pr.cube);
            if (pr.cube == assets::CubeMapping::None) return;
        }
        e.uses.emplace_back(part == Renderer::kLightCookiePart ? light_cookie_key(rec->path) : part == Renderer::kLightProfilePart ? light_profile_key(rec->path) : rec->path, rec->path);
        if (!platform::read_file(source.checked_file(rec->path), raw)) return;
        if (part == Renderer::kLightCookiePart) {
            e.extra->light_cookies.push_back({id, rec->path, std::move(raw), {}, 0, {}});
        } else if (part == Renderer::kLightProfilePart) {
            e.extra->light_profiles.push_back({id, rec->path, std::move(raw), {}, false, {}});
        } else {
            pr.asset_id = id;
            pr.is_cubemap = part == Renderer::kProbeCubePart;
            pr.path = rec->path;
            pr.raw = std::move(raw);
            e.extra->probes.push_back(std::move(pr));
        }
    }

    // On a reader's thread: a picture as bind_texture_asset reads it for a caller that names it by its id.
    void read_caller_texture(Entry& e, assets::Database& source, const assets::Manifest& manifest, std::string_view profile) {
        const auto rec = source.find(assets::AssetId{e.asset});
        if (rec == nullptr) return;
        Texture t;
        t.key = t.path = rec->path;
        t.property = "texture";
        if (rec->path.ends_with(".texture")) {
            assets::TextureFile head;
            std::string herr;
            if (!assets::read_texture_file_header(source.checked_file(rec->path), head, herr) || (head.kind == assets::TextureFile::Kind::Texture2D && !head.packed())) return;
            if (!head.packed()) t.graph_slot_type = head.kind == assets::TextureFile::Kind::Texture3D ? shadergraph::PropertyType::Texture3D : shadergraph::PropertyType::Cubemap;
            if (!read_texture_file(source, e, t)) return;
        } else {
            const bool linear = (e.pictures & Renderer::kLinearTexturePart) != 0;
            t.has_import = read_texture_import(manifest, rec->path, t.import);
            t.spec.srgb = t.has_import && t.import.srgb >= 0 ? t.import.srgb == 1 : !(linear || t.import.normal_map);
            t.spec.role = t.import.normal_map ? assets::TextureRole::Normal : t.has_import ? t.import.role : linear ? assets::TextureRole::Mask : assets::TextureRole::Color;
            t.spec.rgb_normal = true;
            prepare_texture_read(source, manifest, assets::project_texture_table(source.root(), manifest), profile, rec->path, nullptr, e, t);
        }
        e.textures.push_back(std::move(t));
    }

    // On a reader's thread: the files of an asset, the kind it is; `synchronous` for an asset the upload binds whole.
    bool read(Entry& e, assets::Database& source, std::string_view profile, const std::map<std::string, int, std::less<>>& gkw, bool& synchronous) {
        source.ensure_indexed();
        const auto manifest = source.manifest_snapshot();
        if (e.kind == Kind::ExtraDoc && e.extra && e.extra->doc) {
            PreparedExtraDoc& ex = *e.extra;
            const scene::Document& doc = *ex.doc;
            const bool first = ex.part != DocumentPart::Rest, rest = ex.part != DocumentPart::First;
            const std::string scene_name = ex.asked != nullptr ? ex.asked->scene : std::string();
            // an awaited document is a scene somebody edits: what does not load is named, and again only once it had loaded in between
            std::set<std::string, std::less<>> lacks;
            const std::string told_key = scene_name + (rest ? "\nrest" : "\nfirst");
            const auto tell_once = [&](const std::string& what) {
                if (ex.asked == nullptr) return;
                ex.lacking = true;
                std::string line = (scene_name.empty() ? std::string() : "scene " + scene_name + ": ") + what;
                if (!lacks.insert(line).second) return;
                if ([&] { const std::lock_guard lock(mutex); const auto before = told.find(told_key); return before == told.end() || !before->second.contains(line); }())
                    core::emit(core::Severity::Warning, "renderer", line);
            };
            const auto record_of = [&](std::uint64_t id, const scene::Entity& ent, const char* component, const char* field) {
                if (ex.asked == nullptr) return source.find(assets::AssetId{id});
                return source.lookup(assets::AssetId{id}, nullptr, assets::AssetRequester::component_field(scene_name, ent.name, component, field));
            };
            auto ref_of = [](const core::json::Value& c, const char* field) -> std::string {
                const core::json::Value* r = c.find(field);
                return r != nullptr && r->type() == core::json::Type::String ? r->as_string() : std::string();
            };
            // `item` is held as `how` made it, or this part brings it already
            const auto passes = [&](const HeldItem& item, const std::string& how) {
                if (ex.asked == nullptr) return false;
                if (std::any_of(ex.brought.begin(), ex.brought.end(), [&](const auto& b) { return b.first == item && b.second.how == how; })) return true;
                if (!held_from(item, how)) return false;
                ex.passed.push_back(item);
                return true;
            };
            const auto brings = [&](const HeldItem& item, std::string how, assets::ReadMarks marks, std::string store_key = {}) {
                if (ex.asked != nullptr) ex.brought.emplace_back(item, HeldFrom{std::move(how), std::move(marks), std::move(store_key), true});
            };
            const auto marks_of = [&](std::string_view path) {
                assets::ReadMarks marks;
                if (ex.asked != nullptr) marks.add(source.checked_file(path));
                return marks;
            };
            const auto read_shape = [&](const scene::Entity& ent) {
                const auto body = ent.components.find("CsgBody"), shape = ent.components.find("ParticleShape");
                const core::json::Value* source_of = body != ent.components.end() ? body->second.find("source") : nullptr;
                const std::pair<const core::json::Value*, const char*> named[] = {{shape != ent.components.end() ? &shape->second : nullptr, "ParticleShape.mesh"}, {source_of, "CsgBody.source.mesh"}};
                for (const auto& [value, field] : named) {
                    if (value == nullptr || value->type() != core::json::Type::Object || ref_of(*value, "kind") != "Mesh") continue;
                    const std::uint64_t mid = std::strtoull(ref_of(*value, "mesh").c_str(), nullptr, 16);
                    if (mid == 0 || core::is_script_local_id(mid)) continue;
                    if (std::any_of(ex.shape_meshes.begin(), ex.shape_meshes.end(), [&](const PreparedShapeMesh& m) { return m.id == mid; })) continue;
                    const std::string how = assets::import_mark(source, assets::AssetId{mid});
                    if (passes({HeldKind::Shape, mid}, how)) continue;
                    assets::MeshPrimitive prim;
                    core::Sha256 model_hash;
                    std::string merr;
                    if (assets::load_model_primitive(source, assets::AssetId{mid}, prim, model_hash, merr, assets::AssetRequester::engine("streaming", "shape"))) {
                        ex.shape_meshes.push_back(PreparedShapeMesh{mid, std::move(prim)});
                        brings({HeldKind::Shape, mid}, how, {});
                    }
                    else tell_once(ent.name + ": " + field + ": " + merr);
                }
            };
            for (const scene::LocalId lid : doc.all()) {
                const scene::Entity* ent = doc.find(lid);
                if (ent == nullptr) continue;
                if (const auto cit = ent->components.find("Camera"); first && cit != ent->components.end()) {
                    const std::string ref = ref_of(cit->second, "target_texture");
                    if (!ref.empty()) {
                        const std::uint64_t tid = std::strtoull(ref.c_str(), nullptr, 16);
                        const auto rec = core::is_script_local_id(tid) ? nullptr : record_of(tid, *ent, "Camera", "target_texture");
                        if (!core::is_script_local_id(tid) && (rec == nullptr || !passes({HeldKind::Target, tid}, rec->path))) {
                            assets::ReadMarks marks = rec != nullptr ? marks_of(rec->path) : assets::ReadMarks{};
                            std::string text, rerr;
                            core::json::Value v;
                            core::json::ParseError perr;
                            std::uint32_t w = 0, h = 0;
                            TextureFormat target_format{};
                            if (rec != nullptr && platform::read_text(source.checked_file(rec->path), text) &&
                                core::json::parse(text, v, perr) && parse_render_texture_asset(v, w, h, rerr, &target_format)) {
                                ex.render_targets.push_back(PreparedRenderTarget{tid, w, h, rec->path, ref, target_format});
                                brings({HeldKind::Target, tid}, rec->path, std::move(marks));
                            } else {
                                tell_once(ent->name + ": render texture missing: " + ref + (rerr.empty() ? std::string() : " (" + rerr + ")"));
                            }
                        }
                    }
                }
                if (rest && ent->components.contains("Cloth")) {
                    PreparedCloth cloth;
                    std::string why;
                    const auto mr = ent->components.find("MeshRenderer");
                    const std::string worn = mr != ent->components.end() ? ref_of(mr->second, "mesh") : std::string();
                    const assets::AssetId cid = assets::AssetId::parse(ref_of(ent->components.find("Cloth")->second, "asset"));
                    const assets::ManifestEntry* entry = manifest->find(cid);
                    std::string how = assets::import_mark(source, assets::AssetId::parse(worn));
                    if (entry == nullptr) how.clear();
                    if (!how.empty()) how += "\n" + worn + "\n" + entry->path;
                    if (passes({HeldKind::Cloth, cid.value}, how)) {}
                    else if (assets::ReadMarks marks = entry != nullptr ? marks_of(entry->path) : assets::ReadMarks{}; load_cloth(source, *ent, cloth, why)) {
                        ex.cloth.push_back(std::move(cloth));
                        brings({HeldKind::Cloth, cid.value}, std::move(how), std::move(marks));
                    }
                    else if (ex.asked != nullptr) tell_once(ent->name + ": " + why);
                    else core::emit(core::Severity::Warning, "renderer", why);
                }
                for (const char* component : {"Volume", "EnvironmentRegion"}) if (const auto vit = ent->components.find(component); first && vit != ent->components.end()) {
                    const std::string ref = ref_of(vit->second, "profile");
                    if (!ref.empty()) {
                        const std::uint64_t pid = std::strtoull(ref.c_str(), nullptr, 16);
                        const auto rec = source.find(assets::AssetId{pid});
                        const assets::ManifestEntry* entry = rec == nullptr ? manifest->find(assets::AssetId{pid}) : nullptr;
                        const std::string ppath = rec != nullptr ? rec->path : entry != nullptr ? entry->path : std::string();
                        if (!ppath.empty() && passes({HeldKind::Volume, pid}, ppath)) continue;
                        assets::ReadMarks marks = marks_of(ppath);
                        std::string why;
                        if (read_volume(e, source, *manifest, pid, &why, ex.asked != nullptr ? &marks : nullptr)) {
                            bool whole = true;
                            for (const PreparedVolume::Tex& vt : ex.volumes.back().textures)
                                if (vt.raw.empty()) { whole = false; tell_once("volume texture missing: " + vt.key); }
                            if (whole) brings({HeldKind::Volume, pid}, ppath, std::move(marks));
                        } else if (ex.asked != nullptr && !core::is_script_local_id(pid)) {
                            if (ppath.empty()) source.report_missing(assets::AssetId{pid}, assets::AssetRequester::component_field(scene_name, ent->name, component, "profile"));
                            tell_once("volume profile " + ref + (ppath.empty() ? std::string(" is not in the asset manifest") : " (" + ppath + ")" + (why.empty() ? std::string(" does not read") : ": " + why)));
                        }
                    }
                }
                if (const auto pit = ent->components.find("ReflectionProbe"); rest && pit != ent->components.end()) {
                    const auto read_probe = [&](std::uint64_t id, const std::string& path, const std::string& how, Renderer::AssetPart part) {
                        if (passes({HeldKind::Probe, id}, how)) return;
                        assets::ReadMarks marks = marks_of(path);
                        const std::size_t before = ex.probes.size();
                        read_part(e, source, *manifest, id, part);
                        if (ex.probes.size() != before) brings({HeldKind::Probe, id}, how, std::move(marks));
                    };
                    if (const std::string ref = ref_of(pit->second, "baked_texture"); !ref.empty()) {
                        const std::uint64_t bid = std::strtoull(ref.c_str(), nullptr, 16);
                        const auto rec = record_of(bid, *ent, "ReflectionProbe", "baked_texture");
                        if (rec == nullptr) tell_once("reflection probe texture missing: " + ref);
                        else read_probe(bid, rec->path, rec->path, Renderer::kProbeFacesPart);
                    }
                    if (const std::string ref = ref_of(pit->second, "custom_cubemap"); !ref.empty()) {
                        const std::uint64_t cid = std::strtoull(ref.c_str(), nullptr, 16);
                        const auto rec = record_of(cid, *ent, "ReflectionProbe", "custom_cubemap");
                        assets::CubeMapping cube = assets::CubeMapping::None;
                        if (rec != nullptr) if (const assets::ManifestEntry* me = manifest->find_path(rec->path)) if (const core::json::Value* cm = me->settings.find("cube_mapping")) (void)assets::parse_cube_mapping(cm->as_string(), cube);
                        if (rec != nullptr && cube != assets::CubeMapping::None) read_probe(cid, rec->path, rec->path + "\ncube " + std::to_string(static_cast<int>(cube)), Renderer::kProbeCubePart);
                        else tell_once("reflection probe cubemap missing or without cube_mapping: " + ref);
                    }
                }
                if (const auto lit = ent->components.find("Light"); rest && lit != ent->components.end()) {
                    const auto record = [&](std::uint64_t id, const char* field, const std::string& ref) {
                        if (id == 0 || core::is_script_local_id(id)) return std::shared_ptr<const assets::AssetRecord>{};
                        std::shared_ptr<const assets::AssetRecord> rec = record_of(id, *ent, "Light", field);
                        if (rec == nullptr) tell_once("light " + std::string(field) + " " + ref + " is not in the asset database");
                        return rec;
                    };
                    if (const std::string ref = ref_of(lit->second, "cookie"); !ref.empty()) {
                        const std::uint64_t cid = std::strtoull(ref.c_str(), nullptr, 16);
                        if (const auto rec = record(cid, "cookie", ref); rec != nullptr && !passes({HeldKind::Cookie, cid}, rec->path)) {
                            assets::ReadMarks marks = marks_of(rec->path);
                            const std::size_t before = ex.light_cookies.size();
                            std::string ierr;
                            read_part(e, source, *manifest, cid, Renderer::kLightCookiePart);
                            if (ex.light_cookies.size() == before) tell_once("light cookie " + ref + " (" + rec->path + ") did not load");
                            else if (PreparedLightCookie& lc = ex.light_cookies.back(); ex.asked != nullptr && !decode_light_cookie(lc.raw, lc.mips, ierr)) {
                                tell_once("light cookie " + ref + " (" + rec->path + "): " + ierr);
                                ex.light_cookies.pop_back();
                            } else {
                                if (!lc.mips.empty()) lc.raw = {};
                                brings({HeldKind::Cookie, cid}, rec->path, std::move(marks));
                            }
                        }
                    }
                    if (const std::string ref = ref_of(lit->second, "profile"); !ref.empty()) {
                        const std::uint64_t pid = std::strtoull(ref.c_str(), nullptr, 16);
                        if (const auto rec = record(pid, "profile", ref); rec != nullptr && !passes({HeldKind::LightProfile, pid}, rec->path)) {
                            assets::ReadMarks marks = marks_of(rec->path);
                            const std::size_t before = ex.light_profiles.size();
                            std::string ierr;
                            const auto parse = [&](PreparedLightProfile& lp) { return assets::parse_light_profile(std::string_view(reinterpret_cast<const char*>(lp.raw.data()), lp.raw.size()), rec->path, lp.profile, ierr); };
                            read_part(e, source, *manifest, pid, Renderer::kLightProfilePart);
                            if (ex.light_profiles.size() == before) tell_once("light profile " + ref + ": " + rec->path + ": the file did not read");
                            else if (PreparedLightProfile& lp = ex.light_profiles.back(); ex.asked != nullptr && !(lp.parsed = parse(lp))) {
                                tell_once("light profile " + ref + ": " + ierr);
                                ex.light_profiles.pop_back();
                            } else {
                                brings({HeldKind::LightProfile, pid}, rec->path, std::move(marks));
                            }
                        }
                    }
                }
                if (rest) read_shape(*ent);
            }
            if (rest) {
                std::string ierr;
                RenderSettings grid = ex.asked != nullptr && ex.asked->settings != nullptr ? *ex.asked->settings : RenderSettings{};
                if (ex.asked == nullptr) {
                    grid.impostor_frames = impostor_frames.load(std::memory_order_relaxed);
                    grid.impostor_frame_size = impostor_frame_size.load(std::memory_order_relaxed);
                }
                std::vector<ImpostorRequest> requests;
                if (ImpostorsBeside* maker = renderer.impostors_beside(); maker == nullptr) {
                    (void)impostor_requests(doc, grid, requests, ierr);
                    const std::string built = built_texture_profile(source), texture_form = !built.empty() ? built : shaders::default_profile();
                    const assets::ReadMarks before;
                    const auto how_of = [&](const ImpostorRequest& r) {
                        const std::string mesh = assets::import_mark(source, assets::AssetId::parse(r.mesh));
                        return mesh.empty() ? mesh : mesh + "\n" + assets::impostor_derivation_key(core::Sha256{}, r.settings).hex() + "\n" + texture_form;
                    };
                    std::erase_if(requests, [&](const ImpostorRequest& r) { return passes({HeldKind::Impostor, r.key}, how_of(r)); });
                    (void)derive_impostors(source, requests, texture_form, ex.impostors, ierr, ImpostorDerivation{.capture = may_capture(renderer)});
                    if (ex.asked != nullptr) for (const ProjectImpostor& pi : ex.impostors) {
                        assets::ReadMarks marks = before;
                        for (const std::string& path : pi.sources) marks.add(source.checked_file(path));
                        if (!pi.capture_path.empty()) marks.add(platform::join(project->folder(), pi.capture_path));
                        brings({HeldKind::Impostor, pi.key}, how_of(pi), std::move(marks));
                    }
                } else if (ex.asked == nullptr) {  // a document's own were asked for by its bind
                    (void)impostor_requests(doc, grid, requests, ierr);
                    const bool scenes = [&] { const std::lock_guard lock(mutex); return e.scene_owned; }();
                    maker->want(std::move(requests), scenes ? Renderer::AssetOwner::Scenes : Renderer::AssetOwner::Streamed);
                }
                if (!ierr.empty()) {
                    if (ex.asked != nullptr) tell_once("impostors: " + ierr);
                    else core::emit(core::Severity::Warning, "renderer", "streamed impostors: " + ierr);
                }
            }
            if (rest && ex.asked != nullptr) {
                std::string cells, herr;
                const HeldItem far_set{HeldKind::FarField, scene::scene_asset_id(scene_name)};
                const bool baked = ex.asked->far_field && hlod_folder(*project, scene_name, cells, herr);
                assets::ReadMarks far_marks;
                if (baked) far_marks.add(platform::join(cells, "index.json"));  // it names each cell's content
                if (baked && passes(far_set, cells)) ex.far_field_done = true;
                else if (ex.asked->far_field && (!baked || !load_scene_hlod(cells, ex.far_field, herr, project->resolved_root().get()))) {
                    ex.far_field.clear();
                    ex.far_field_failed = true;
                    tell_once("far field: " + herr);
                } else if (!ex.far_field.empty()) {
                    brings(far_set, cells, std::move(far_marks), "scene:" + scene_name);
                }
                const assets::TextureTableView table_view = assets::project_texture_table(source.root(), *manifest);
                for (const DocumentSinkBeside& sink : ex.asked->effects ? document_sinks_beside() : std::vector<DocumentSinkBeside>{}) {
                    std::vector<SinkDocument> more;
                    std::string serr;
                    if (!sink.read(source, doc, more, ex.asked->asker, ex.expected, serr)) tell_once(serr);
                    for (const SinkDocument& d : more) {
                        for (const scene::LocalId lid : d.document.all()) if (const scene::Entity* ent = d.document.find(lid); ent != nullptr) read_shape(*ent);
                        const std::vector<std::uint64_t> ids = scene::document_asset_ids(d.document);
                        ex.named.insert(ex.named.end(), ids.begin(), ids.end());
                        if ((ex.asked->serial >> 63) != 0) scene_draws(d.document, ex.draws, ex.skins);
                        if (d.textures.empty() && d.linear_textures.empty()) continue;
                        SinkTextures& owned = ex.sink_textures.emplace_back();
                        owned.owner_asset = d.owner_asset;
                        for (const bool linear : {false, true})
                            for (const std::uint64_t id : linear ? d.linear_textures : d.textures) read_sink_texture(source, *manifest, table_view, profile, d.label, id, linear, e, owned);
                    }
                }
            }
            if (ex.asked != nullptr) {
                const std::lock_guard lock(mutex);
                told[told_key] = std::move(lacks);
            }
            ex.made_impostors.resize(ex.impostors.size());
            return true;
        }
        if (e.asset != 0) {
            e.kind = Kind::Environment;
            e.extra = std::make_unique<PreparedExtraDoc>();
            e.unread_pictures = e.pictures;
            for (const Renderer::AssetPart part : {Renderer::kProbeFacesPart, Renderer::kProbeCubePart, Renderer::kLightCookiePart, Renderer::kLightProfilePart})
                if ((e.pictures & part) != 0) read_part(e, source, *manifest, e.asset, part);
            if ((e.pictures & Renderer::kTexturePart) != 0) read_caller_texture(e, source, *manifest, profile);
            return true;
        }
        // a sprite, an atlas or a Single texture: its page, read once for the sprites of it wanted meanwhile (manual 46)
        if (const std::uint64_t page = sprite_page_of(source, e.id); page != 0) {
            e.kind = Kind::Sprite;
            std::shared_ptr<SpritePage> shared;
            if (!e.alone) {
                const std::lock_guard lock(mutex);
                if (const auto it = sprite_reads.find(page); it != sprite_reads.end() && it->second.generation == e.generation) shared = it->second.page.lock();
            }
            if (shared == nullptr) {
                auto fresh = std::make_shared<SpritePage>();
                std::string serr;
                if (!prepare_sprite_page(source, e.id, sprite_bind_profile(source), fresh->page, serr)) {
                    core::emit(core::Severity::Warning, "renderer", "streamed sprite " + e.key + ": " + serr);
                    return false;
                }
                shared = std::move(fresh);
                const std::lock_guard lock(mutex);
                if (!e.alone) sprite_reads[page] = {e.generation, shared};
            }
            e.sprite = std::move(shared);
            return true;
        }
        const auto rec = source.find(manifest->resolve(assets::AssetId{e.id}));
        if (const assets::ManifestEntry* me = rec == nullptr ? manifest->find(assets::AssetId{e.id}) : nullptr; (rec != nullptr ? rec->path : me != nullptr ? me->path : std::string()).ends_with(".volume.json")) {
            e.kind = Kind::Environment;
            e.extra = std::make_unique<PreparedExtraDoc>();
            return read_volume(e, source, *manifest, e.id);
        }
        const assets::TextureTableView table_view = assets::project_texture_table(source.root(), *manifest);
        if (rec != nullptr && rec->path.ends_with(".json")) {
            std::string text, error;
            core::json::Value v;
            core::json::ParseError perr;
            const bool there = platform::read_text(source.checked_file(rec->path), text);
            if (!there || !core::json::parse(text, v, perr)) {
                core::emit(core::Severity::Warning, "renderer", "streamed asset " + rec->path + (there ? ": " + perr.message : std::string(" does not read")));
                return false;
            }
            if (const core::json::Value* sh = v.find("shader");
                (sh != nullptr && sh->type() == core::json::Type::String && SkyboxMaterial::is_skybox_shader(sh->as_string())) ||
                rec->path.ends_with(".skybox.json")) {
                std::string serr;
                if (!e.skybox.from_json(v, serr)) {
                    core::emit(core::Severity::Warning, "renderer", "streamed skybox " + rec->path + ": " + serr);
                    e.kind = Kind::Foreign;
                    return true;
                }
                e.kind = Kind::Skybox;
                e.coming.end();  // its pictures are read here and now: no other one waits for that
                for (auto& [prop, key] : e.skybox.textures) {
                    PreparedSkyboxTex st;
                    st.prop = prop;
                    st.orig_ref = key;
                    key = resolve_manifest_path(*manifest, key);
                    st.key = key;
                    e.uses.emplace_back(key, key);
                    if (const assets::ManifestEntry* me = manifest->find_path(key)) {
                        std::string serr2;
                        if (assets::parse_sampler_settings(me->settings, st.sampler, serr2)) st.has_sampler = true;
                        if (const core::json::Value* s = me->settings.find("srgb"); s != nullptr && s->type() == core::json::Type::Bool) {
                            st.has_explicit_srgb = true;
                            st.explicit_srgb = s->as_bool();
                        }
                        if (const core::json::Value* cm = me->settings.find("cube_mapping"); cm != nullptr && cm->type() == core::json::Type::String) {
                            (void)assets::parse_cube_mapping(cm->as_string(), st.cube);
                        }
                    }
                    if (!key.empty()) (void)platform::read_file(source.checked_file(key), st.raw_bytes);
                    st.gone = source.find_path(key) == nullptr;
                    e.skybox_textures.push_back(std::move(st));
                }
                return true;
            }
            const MaterialJsonKind mkind = material_json_kind(v);
            if (mkind == MaterialJsonKind::None) { read_foreign(e, rec->path); return true; }
            if (mkind == MaterialJsonKind::Graph) {
                e.kind = Kind::GraphMaterial;
                e.coming.end();  // as a sky's: a graph takes its time
                const auto kw_lookup = [&gkw](std::string_view name, int fallback) {
                    const auto it = gkw.find(name);
                    return it != gkw.end() ? it->second : fallback;
                };
                (void)prepare_graph_material(e.key, v, source.assets_dir(), kw_lookup, e.prepared_graph, {}, reader_guids.get(manifest, source.assets_dir()));
                for (const std::string& file : e.prepared_graph.files) e.uses.emplace_back("", file);
                for (const PreparedGraphTextureSlot& slot : e.prepared_graph.textures) {
                    Texture t;
                    t.key = slot.reference;
                    t.property = slot.property;
                    t.graph_slot_type = slot.type;
                    const std::string path = t.key.find('#') == std::string::npos ? resolve_manifest_path(*manifest, t.key) : std::string();
                    if (slot.type != shadergraph::PropertyType::Texture2D) {
                        const std::string fpath = !path.empty() ? path : t.key;
                        t.path = fpath;
                        if (fpath.ends_with(".texture") && read_texture_file(source, e, t)) e.textures.push_back(std::move(t));
                        continue;
                    }
                    if (!path.empty()) t.has_import = read_texture_import(*manifest, path, t.import);
                    const std::optional<bool> explicit_srgb = slot.srgb_given ? std::optional<bool>(slot.srgb) : std::nullopt;
                    t.spec = resolve_material_texture_spec(MaterialFamily::Surface, slot.property, t.has_import ? &t.import : nullptr, explicit_srgb, true, slot.texture_default, slot.linear);
                    prepare_texture_read(source, *manifest, table_view, profile, rec->path, nullptr, e, t);
                    e.textures.push_back(std::move(t));
                }
                return true;
            }
            e.kind = Kind::Material;
            if (!e.material.from_json(v, error)) {
                e.material_error = error;
                synchronous = true;
                return true;
            }
            e.diffusion = read_project_diffusion(source, *manifest, e.material, rec->path);
            if (e.diffusion) {
                if (!e.diffusion->path.empty()) e.uses.emplace_back("", e.diffusion->path);
                if (!e.diffusion->loaded) e.missed = true;
            }
            const MaterialFamily f = e.material.family();
            if (f == MaterialFamily::Skybox) {
                e.kind = Kind::Skybox;
                e.skybox = std::move(e.material.skybox);
                for (auto& [prop, key] : e.skybox.textures) {
                    PreparedSkyboxTex st;
                    st.prop = prop;
                    st.orig_ref = key;
                    key = resolve_manifest_path(*manifest, key);
                    st.key = key;
                    e.uses.emplace_back(key, key);
                    if (const assets::ManifestEntry* me = manifest->find_path(key)) {
                        std::string serr2;
                        if (assets::parse_sampler_settings(me->settings, st.sampler, serr2)) st.has_sampler = true;
                        if (const core::json::Value* s = me->settings.find("srgb"); s != nullptr && s->type() == core::json::Type::Bool) {
                            st.has_explicit_srgb = true;
                            st.explicit_srgb = s->as_bool();
                        }
                        if (const core::json::Value* cm = me->settings.find("cube_mapping"); cm != nullptr && cm->type() == core::json::Type::String) {
                            (void)assets::parse_cube_mapping(cm->as_string(), st.cube);
                        }
                    }
                    if (!key.empty()) (void)platform::read_file(source.checked_file(key), st.raw_bytes);
                    st.gone = source.find_path(key) == nullptr;
                    e.skybox_textures.push_back(std::move(st));
                }
                return true;
            }
            if (f == MaterialFamily::Terrain) {
                e.coming.end();  // as a sky's
                bool has_holes_array = false;
                if (table_view.state == assets::TextureTableState::Ready && table_view.table != nullptr) {
                    if (const auto mit = table_view.table->terrain_arrays.find(rec->path); mit != table_view.table->terrain_arrays.end()) {
                        for (const auto& [kind, entry] : mit->second) {
                            PreparedTerrainArray ta;
                            ta.kind = kind;
                            if (kind == "holes") has_holes_array = true;
                            ta.blobs.reserve(entry.keys.size());
                            for (const core::Sha256& key : entry.keys) {
                                std::vector<std::uint8_t> bytes;
                                assets::TextureBlob blob;
                                if (!source.derivations().read(key, bytes) || !assets::deserialize_texture(bytes, blob) || !valid_derived_2d_blob(blob) ||
                                    blob.width != entry.width || blob.height != entry.height || blob.format != entry.format) {
                                    e.terrain_pack_error = true;
                                    e.terrain_pack_error_text = "built pack missing or corrupt derived terrain slice " + rec->path + "#" + kind + " (key " + key.hex() + ")";
                                    e.terrain_arrays.clear();
                                    break;
                                }
                                ta.blobs.push_back(std::move(blob));
                            }
                            if (e.terrain_pack_error) break;
                            e.terrain_arrays.push_back(std::move(ta));
                        }
                    }
                } else if (table_view.state == assets::TextureTableState::Broken) {
                    e.terrain_pack_error = true;
                    e.terrain_pack_error_text = table_view.error;
                } else {
                    TerrainMaterialPlan tplan;
                    std::string terr;
                    if (plan_terrain_material_arrays(source, rec->path, tplan, terr)) {
                        for (TerrainArrayPlan& ap : tplan.arrays) {
                            PreparedTerrainArray ta;
                            ta.kind = std::move(ap.kind);
                            if (ta.kind == "holes") has_holes_array = true;
                            ta.slice_plans = std::move(ap.slices);
                            e.terrain_arrays.push_back(std::move(ta));
                        }
                    }
                }
                // the arrays hold the layers' pictures: a changed one brings the material again
                for (const auto& [property, reference] : e.material.textures)
                    if (std::string path = resolve_manifest_path(*manifest, reference); !path.empty()) e.uses.emplace_back("", std::move(path));
                for (const MaterialTextureSlot& slot : kMaterialTextureSlots) {
                    if (slot.family != f || slot.count != SlotCount::One) continue;  // the layers' maps are the arrays above
                    const std::string property(slot.name);
                    const auto hit = e.material.textures.find(property);
                    if (e.terrain_pack_error || hit == e.material.textures.end() || hit->second.empty() || (has_holes_array && property == "_TerrainHolesTexture")) continue;
                    Texture t;
                    t.key = hit->second;
                    t.property = property;
                    const std::string path = resolve_manifest_path(*manifest, hit->second);
                    if (!path.empty()) t.has_import = read_texture_import(*manifest, path, t.import);
                    t.spec = resolve_material_texture_spec(f, property, t.has_import ? &t.import : nullptr);
                    prepare_texture_read(source, *manifest, table_view, profile, rec->path, nullptr, e, t);
                    e.textures.push_back(std::move(t));
                }
                return true;
            }
            for (const auto& [property, reference] : e.material.textures) {
                if (reference.empty()) continue;
                Texture t;
                t.key = reference;
                t.property = property;
                const std::string path = reference.find('#') == std::string::npos ? resolve_manifest_path(*manifest, reference) : std::string();
                if (!path.empty()) t.has_import = read_texture_import(*manifest, path, t.import);
                if (reference.find('#') != std::string::npos) t.has_import = read_model_map_import(source, *manifest, reference, t.import);
                t.spec = resolve_material_texture_spec(f, property, t.has_import ? &t.import : nullptr);
                prepare_texture_read(source, *manifest, table_view, profile, rec->path, nullptr, e, t);
                e.textures.push_back(std::move(t));
            }
            return true;
        }
        if (const auto owner = rec == nullptr ? source.find_subasset_owner(assets::AssetId{e.id}) : nullptr; owner != nullptr) {
            const std::uint64_t id = source.resolve_id(assets::AssetId{e.id}).value;
            const auto take = std::ranges::find_if(owner->subassets, [&](const assets::SubAsset& s) { return s.id.value == id; });
            if (take != owner->subassets.end() && take->name.starts_with("clip:")) { read_foreign(e, owner->path + " " + take->name); return true; }
            if (take != owner->subassets.end() && take->name.starts_with("mesh:") && !e.replace && !e.alone) {
                e.claim = loaders.claims().ask(e.id, owner->content_hash, e.other, e.bound_by_other);
                if (e.waits_for_other = e.claim == nullptr; e.waits_for_other) { e.kind = Kind::Mesh; return true; }
            }
        }
        std::vector<assets::MeshPrimitive> prims;
        core::Sha256 hash;
        std::string error;
        if (!e.renewed && heads.take(e.id, e.generation, e.head) && (!e.head.reverse || renderer.levels_beside())) {
            e.kind = Kind::Mesh;
            e.model_hash = e.head.source;
            e.blobs = std::move(e.head.parts);
            e.bounds_ready = head_bounds(e.blobs, e.bounds_min, e.bounds_max);
            e.levels_later = e.head.reverse;
            if (e.head.reverse && packed) {
                const auto owner = rec ? rec : source.find_subasset_owner(assets::AssetId{e.id});
                if (owner) e.level_files.push_back(source.checked_file(owner->path));
                for (const auto& blob : e.blobs) if (!blob.lods.empty())
                    e.level_files.push_back(source.derivations().path_of(assets::mesh_derivation_key(e.model_hash, blob.lods.back().mesh.name, assets::MeshTarget{})));
            }
            return true;
        }
        e.head = {};
        if (assets::load_model_primitives(source, assets::AssetId{e.id}, prims, hash, error, assets::AssetRequester::engine("streaming", "mesh"))) {
            e.kind = Kind::Mesh;
            e.bounds_ready = compute_mesh_bounds(prims, e.bounds_min, e.bounds_max);
            // a mesh with joints binds its skin whoever asked for it: a chunk names its meshes alone
            const bool asked = [&] { const std::lock_guard lock(mutex); return e.need_skin || e.skin_probe.load(std::memory_order_relaxed); }();
            if (asked || std::ranges::any_of(prims, [](const assets::MeshPrimitive& p) { return !p.joints.empty(); })) {
                std::string serr;
                const bool skin_read = assets::load_model_skin(source, assets::AssetId{e.id}, e.skin, serr, assets::AssetRequester::engine("streaming", "skin"));
                e.skin_ok = skin_read;
                if (const auto read = g_skin_reader.load(std::memory_order_acquire); read != nullptr && skin_read) read(e.id, e.skin.joints);
            }
            if (e.renewed && model_reader)
                if (const auto model = rec != nullptr ? rec : source.find_subasset_owner(assets::AssetId{e.id}); model != nullptr) e.publish = model_reader({folder, *model, e.id, prims, e.skin.joints});
            e.prims = std::move(prims);
            e.model_hash = hash;
            return true;
        }
        if (assets::ModelMaterial mm; rec == nullptr && assets::load_model_material(source, assets::AssetId{e.id}, mm, error, assets::AssetRequester::engine("streaming", "material"))) {
            e.kind = Kind::Material;
            e.material = MaterialAsset::from_model_material(mm.material, mm.model_path);
            e.model_mat_issues = model_material_issues(mm.material);
            e.model_mat_label = mm.model_path + " " + mm.material.name;
            e.held_model = mm.model;
            for (const auto& [property, reference] : e.material.textures) {
                if (reference.empty()) continue;
                Texture t;
                t.key = reference;
                t.property = property;
                t.has_import = read_model_map_import(source, *manifest, reference, t.import);
                t.spec = resolve_material_texture_spec(MaterialFamily::Surface, property, t.has_import ? &t.import : nullptr);
                prepare_texture_read(source, *manifest, table_view, profile, e.model_mat_label, e.held_model, e, t);
                e.textures.push_back(std::move(t));
            }
            return true;
        }
        if (rec == nullptr) return false;
        read_foreign(e, rec->path);
        return true;
    }

    static void read_foreign(Entry& e, std::string_view path) {
        e.kind = Kind::Foreign;
        if (const auto read = g_foreign_reader.load(std::memory_order_acquire); read != nullptr) read(e.id, path);
    }

    [[nodiscard]] static std::uint64_t source_bytes_of(const assets::MeshPrimitive& v) {
        const auto payload = [](const auto& of) { return of.size() * sizeof(of.front()); };
        return payload(v.positions) + payload(v.normals) + payload(v.tangents) + payload(v.colors) + payload(v.uv0) + payload(v.uv1) + payload(v.uv2) + payload(v.uv3)
             + payload(v.joints) + payload(v.weights) + payload(v.joints1) + payload(v.weights1) + payload(v.smoothing_groups) + payload(v.hard_edges) + payload(v.indices);
    }
    static std::uint64_t reserve_decode(const Entry& e) {
        if (e.kind == Kind::Sprite && e.sprite) return std::min<std::uint64_t>(kAlone, e.sprite->page.bytes);
        if (e.kind == Kind::Mesh) {
            std::uint64_t total = 0;
            for (const assets::MeshPrimitive& v : e.prims)
                total += source_bytes_of(v) + v.positions.size() * (sizeof(GpuVertex) + sizeof(GpuUv23)) + v.indices.size() * sizeof(v.indices.front());
            return std::min(total, kAlone);
        }
        if ((e.kind != Kind::Material && e.kind != Kind::GraphMaterial) || !e.terrain_arrays.empty()) return kAlone;
        std::uint64_t bytes = 0;
        for (const Texture& t : e.textures) if (t.first) bytes = std::min(bytes + t.read->reserve, kAlone);
        return bytes;
    }

    // On a loader's thread: the texels of `r`, in a texture of the store where the device takes one from any thread.
    void load_texture(TextureRead& r, const std::shared_ptr<assets::Database>& db_source, const std::array<rhi::Format, 3>& wide, bool pooled, LoadUploads::Batch* batch, LoadUploads::Wait wait) {
        auto& source = *db_source;
        const TextureStore& store = renderer.textures();
        TextureStore::TextureLevels chain;
        if (r.is_texture_file) {
            if (batch != nullptr && store.levels_of(r.texture_file, chain)) keep_made(r, store.load(*batch, chain, wait, r.own));
            return;
        }
        if (r.cached && renderer.coarse_loading() && jobs::started() &&
            HeadReads::texture(source.derivations().path_of(r.cache_key), r.head, r.blob))
            r.has_blob = r.from_cache = true;
        if (r.cached && !r.has_blob && !read_derived(source.derivations(), r.cache_key, r) && !r.has_plan) {
            if (r.unread.empty()) r.skipped = true;  // each material reads it again, for itself
            else r.pack_error = r.unread;
            return;
        }
        if (!r.has_blob) decode_texture(r, source, wide, pooled && batch == nullptr);
        else r.count(blob_bytes(r.blob));
        if (r.has_blob && renderer.coarse_loading() && jobs::started())
            HeadReads::local_texture(r.head, r.blob, r.cached ? db_source : nullptr, r.cache_key);
        if (r.has_blob && r.cached && r.head.sizes.empty()) r.level_source = HeadReads::whole_source(r.blob, db_source, r.cache_key);
        r.plan = {};
        r.has_plan = false;
        if (batch == nullptr || (!r.has_blob && r.mips.empty())) return;
        if (r.has_blob ? store.levels_of(r.blob, chain) : store.levels_of(r.mips, chain)) keep_made(r, store.load(*batch, chain, wait, r.own));
    }

    // An invalid one leaves the texels to the store's owner.
    void keep_made(TextureRead& r, TextureStore::LoadedTexture&& made) {
        r.made = std::move(made);
        if (!r.made.valid()) return;
        r.made.source = std::move(r.level_source);
        r.blob = {};
        r.mips = {};
        r.texture_file.rgba8 = {};
        r.count(0);
        const std::lock_guard lock(mutex);
        ++c.textures_loaded;
        c.loaded_bytes += r.made.kept_bytes;
    }

    // A texture as a derived blob or a decoded mip chain; `wide` the 16-bit formats of one, two and four channels.
    void decode_texture(TextureRead& r, assets::Database& source, const std::array<rhi::Format, 3>& wide, bool pooled) {
        if (r.has_plan) {
            std::string derr;
            bool derived = false;
            {
                std::optional<DerivationScope> derivation;
                if (!source.derivations().has(r.plan.key)) derivation.emplace(derivations_running, derivations_started, derivations_ended);
                derived = derive_planned_texture(source.derivations(), r.plan, r.blob, derr);
            }
            r.has_blob = r.was_derived = derived && valid_derived_2d_blob(r.blob);
            if (r.has_blob) r.count(blob_bytes(r.blob));
            else core::emit(core::Severity::Warning, "renderer", "texture " + r.key + ": " + derr);
            return;
        }
        std::string why;
        if (r.model != nullptr) {
            r.decoded = assets::decode_model_texture_pixels(r.assets_dir, r.model_path, *r.model, r.model_role, r.model_image, r.image, why, r.model_file);
            r.model.reset();
        } else if (!r.decoded) {
            r.decoded = assets::decode_image(r.file, r.image, why);
        }
        r.file = {};
        if (!r.decoded) {
            core::emit(core::Severity::Warning, "renderer", "texture " + r.key + " did not decode: " + why);
            return;
        }
        if (!prepare_material_image(r.image, r.spec.srgb, r.spec.role, r.import.compression, r.property, r.key, why, r.spec.rgb_normal, r.spec.narrow_height)) {
            core::emit(core::Severity::Warning, "renderer", why);
            return;
        }
        assets::MipSettings mips = r.import.mips;
        mips.edge_u = r.import.sampler.wrap_u;
        mips.edge_v = r.import.sampler.wrap_v;
        const assets::MipBuildScope mip_scope(assets::MipBuildCause::AssetBind);
        r.mips = assets::build_mips(r.image, r.spec.role == assets::TextureRole::Normal ? assets::TextureRole::Normal : assets::TextureRole::Color, r.import.max_size, mips);
        r.image = {};
        if (r.mips.empty()) return;
        const assets::Image& top = r.mips.front();
        const rhi::Format fmt = top.format == assets::PixelFormat::RGBA8 ? (top.srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm)
                              : top.format == assets::PixelFormat::RGBA16 ? (top.channels == 1 ? wide[0] : top.channels == 2 ? wide[1] : wide[2])
                              : rhi::Format::RGBA32Float;
        r.count(TextureStore::upload_bytes(r.mips, fmt));
        if ((!pooled && !renderer.coarse_loading()) || top.format != assets::PixelFormat::RGBA8) return;
        r.blob.format = fmt;
        r.blob.width = top.width;
        r.blob.height = top.height;
        r.blob.srgb = top.srgb;
        assets::texture_mean_rgba8(top.pixels, r.blob.srgb, r.blob.mean);
        r.blob.has_mean = true;
        r.blob.mips.reserve(r.mips.size());
        for (auto& level : r.mips) r.blob.mips.push_back({level.width, level.height, std::move(level.pixels)});
        r.mips.clear();
        r.has_blob = true;
    }

    // A mesh that did not come from the cache whole: at its full level now, the others are wanted once it is bound.
    [[nodiscard]] bool later_levels(assets::Database& source, const Entry& e) const {
        return renderer.levels_beside() && !assets::meshes_derived(source.derivations(), e.model_hash, e.prims, assets::MeshTarget{});
    }
    [[nodiscard]] static bool shaped(const assets::MeshBlob& b) { return !b.lods.empty() && !b.lods.front().mesh.shapes.empty(); }

    // Whether loader threads finish all of it. What they could not is read alone, and the frame's upload fills it.
    [[nodiscard]] bool made_by_loaders(const Entry& e) const {
        if (e.kind == Kind::Material || e.kind == Kind::GraphMaterial) return !e.alone || e.terrain_arrays.empty();
        return !e.alone;
    }

    // The files of a build's packs that hold these entries of the derivation cache; none for a project on disk.
    [[nodiscard]] std::vector<std::string> entry_files(assets::Database& source, std::span<const core::Sha256> keys) const {
        std::vector<std::string> files;
        if (packed) for (const core::Sha256& k : keys) files.push_back(source.derivations().path_of(k));
        return files;
    }

    struct PartBytes { std::uint64_t loaded = 0, left = 0; };  // on the device, and what the upload step still has to copy
    // One more part of a light entry, `name` for the hurries; it keeps `held` bytes on the CPU until a loader has it.
    template <class Work> void load_part(Entry& e, const std::shared_ptr<assets::Database>& source, const void* name, std::uint64_t held, Work work, std::vector<std::string> files = {}) {
        prepared->add(held);
        e.open_parts.fetch_add(1, std::memory_order_relaxed);
        loaders.run(name, [this, p = &e, source, held, work = std::move(work)](LoadUploads::Batch* batch, LoadUploads::Wait wait) {
            const PartBytes got = stopping.load(std::memory_order_relaxed) ? PartBytes{} : work(*batch, wait);
            {
                const std::lock_guard lock(mutex);
                sub_prepared_bytes(held);
                p->bytes += got.loaded + got.left;
                p->cpu_bytes += got.left;
                c.loaded_bytes += got.loaded;
            }
            part_loaded(*p, source);
        }, std::move(files));
        if (hurried_now.load(std::memory_order_relaxed)) loaders.first(name);
    }
    void hurry_parts(const Entry& e) {
        if (e.light && e.kind == Kind::Mesh) loaders.first(&e);
        for (const PreparedSkyboxTex& st : e.skybox_textures) loaders.first(&st);
        for (const PreparedTerrainArray& ta : e.terrain_arrays) loaders.first(&ta);
        if (e.sprite != nullptr && !e.sprite->load.ended()) loaders.first(e.sprite.get());
        if (e.light && e.extra != nullptr) loaders.first(e.extra.get());
        for (const Texture& t : e.textures) if (t.read != nullptr && !t.read->loaded()) loaders.first(t.read.get());
    }

    void load_mesh(Entry& e, const std::shared_ptr<assets::Database>& source) {
        std::uint64_t held = 0;
        std::vector<core::Sha256> forms;
        for (const assets::MeshPrimitive& p : e.prims) {
            held += source_bytes_of(p);
            if (packed) forms.push_back(assets::mesh_derivation_key(e.model_hash, p.name, assets::MeshTarget{}));
        }
        load_part(e, source, &e, held, [this, p = &e, source](LoadUploads::Batch& batch, LoadUploads::Wait wait) {
            PartBytes got;
            const auto part_key = [&] {
                const auto index = p->made.size() - 1;
                return index ? p->key + "#" + std::to_string(index) : p->key;
            };
            if (p->blobs.empty()) p->levels_later = later_levels(*source, *p);
            const auto origin = mesh_source(*source, p->id);
            for (const auto& blob : p->blobs) {
                const auto lods = MeshStore::prepare(blob, p->head.reverse ? blob.lods.size() - 1 : 0, origin);
                got.loaded += MeshStore::upload_bytes(lods);
                LoadedPart& part = p->made.emplace_back(renderer);
                part.mesh = HeadReads::load_mesh(renderer.meshes(), part_key(), batch, lods, wait);
            }
            p->blobs.clear();
            for (assets::MeshPrimitive& prim : p->prims) {
                const assets::MeshBlob blob = p->levels_later ? assets::full_level(std::move(prim)) : derived_levels(*source, prim, p->model_hash);
                const std::vector<MeshStore::PreparedLod> lods = MeshStore::prepare(blob, 0, origin);
                got.loaded += MeshStore::upload_bytes(lods);
                LoadedPart& part = p->made.emplace_back(renderer);
                part.mesh = HeadReads::load_mesh(renderer.meshes(), part_key(), batch, lods, wait);
                if (p->skin_ok || shaped(blob)) part.skin = renderer.load_skin(&batch, blob, p->skin.inverse_bind, wait);
            }
            p->prims = {};
            return got;
        }, entry_files(*source, forms));
    }

    // False without room or a device for it: its texels stay for the upload step.
    [[nodiscard]] bool make(MadeTexture& made, const TextureStore::TextureLevels& from, LoadUploads::Batch& batch, LoadUploads::Wait wait) const {
        const TextureStore& store = renderer.textures();
        made = MadeTexture(store, store.load(batch, from, wait));
        return made.valid();
    }
    static void drop_texels(std::span<assets::TextureBlob> blobs) {
        for (assets::TextureBlob& b : blobs) for (assets::TextureMip& m : b.mips) m.bytes = {};
    }

    void load_page(SpritePage& p, LoadUploads::Batch& batch, LoadUploads::Wait wait) {
        const TextureStore& store = renderer.textures();
        TextureStore::TextureLevels from;
        PreparedSpritePage& page = p.page;
        const bool some = page.array ? store.levels_of(page.layers, store.mip_limit(), from) : !page.layers.empty() ? store.levels_of(page.layers.front(), from) : store.levels_of(page.image, false, from);
        if (!some || !make(p.made, from, batch, wait)) return;
        p.has_texels = false;
        drop_texels(page.layers);
        page.image.pixels = {};
        const std::lock_guard lock(mutex);
        c.loaded_bytes += p.made.bytes();
    }

    // What a document names beside its textures. The whole of it goes first when a frame's thread waits for it.
    void load_document(Entry& e, const std::shared_ptr<assets::Database>& source) {
        PreparedExtraDoc& ex = *e.extra;
        const TextureStore& store = renderer.textures();
        for (PreparedVolume& pv : ex.volumes) for (PreparedVolume::Tex& vt : pv.textures) {
            if (vt.raw.empty()) continue;
            load_part(e, source, &ex, vt.raw.size(), [this, &store, p = &vt](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
                TextureStore::TextureLevels from;
                if (!decode_post_texture(*p)) return {};
                if (!store.levels_of(p->img, true, from) || !make(p->made, from, batch, wait)) return {0, p->cpu_bytes};
                p->img.pixels = {};
                p->cpu_bytes = 0;
                return {p->made.bytes(), 0};
            });
        }
        for (PreparedProbe& pr : ex.probes) {
            if (pr.raw.empty()) continue;
            load_part(e, source, &ex, pr.raw.size(), [this, &store, p = &pr](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
                TextureStore::TextureLevels from;
                if (!decode_probe(*p)) return {};
                if (!p->is_cubemap || !store.levels_of(p->faces, from) || !make(p->made, from, batch, wait)) return {0, p->cpu_bytes};  // the probes' atlas takes a face strip itself
                p->faces = {};
                p->cpu_bytes = 0;
                return {p->made.bytes(), 0};
            });
        }
        for (PreparedLightCookie& lc : ex.light_cookies) {
            if (lc.raw.empty() && lc.mips.empty()) continue;
            load_part(e, source, &ex, lc.raw.size(), [this, &store, p = &lc](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
                TextureStore::TextureLevels from;
                if (!decode_cookie(*p)) return {};
                if (!store.levels_of(p->mips, from)) return {0, p->cpu_bytes};
                from.full.residency = rhi::BindlessResidency::Global;
                if (!make(p->made, from, batch, wait)) return {0, p->cpu_bytes};
                for (assets::Image& m : p->mips) m.pixels = {};
                p->cpu_bytes = 0;
                return {p->made.bytes(), 0};
            });
        }
        for (PreparedLightProfile& lp : ex.light_profiles) load_part(e, source, &ex, lp.raw.size(), [this, &store, p = &lp](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
            TextureStore::TextureLevels from;
            if (!parse_profile(*p) || !store.levels_of(light_profile_table(p->profile), true, from)) return {};
            from.full.residency = rhi::BindlessResidency::Global;
            return {make(p->made, from, batch, wait) ? p->made.bytes() : 0, 0};
        });
        for (std::size_t i = 0; i < ex.impostors.size(); ++i) {
            const std::uint64_t held = impostor_bytes(ex.impostors[i]);
            load_part(e, source, &ex, held, [this, &store, held, pi = &ex.impostors[i], to = &ex.made_impostors[i]](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
                PartBytes got;
                std::vector<assets::TextureBlob> pair;
                for (std::uint32_t k = 0; k < Renderer::kImpostorArrays; ++k) {
                    TextureStore::TextureLevels from;
                    if (!store.levels_of(Renderer::impostor_layers(pi->blob, pi->textures, k, pair), store.mip_limit(), from, TextureStore::LayerMeans::Unread) || !make(to->arrays[k], from, batch, wait)) {
                        to->cpu_bytes = held;
                        return {got.loaded, held};
                    }
                    got.loaded += to->arrays[k].bytes();
                }
                for (assets::TextureBlob* b : {&pi->textures.albedo, &pi->textures.normal, &pi->textures.depth, &pi->textures.surface, &pi->textures.emission}) drop_texels({b, 1});
                return got;
            });
        }
        if (ex.far_field.empty()) return;
        std::uint64_t held = 0;
        for (const assets::HlodProxy& p : ex.far_field) held += proxy_bytes(p);
        load_part(e, source, &ex, held, [this, x = &ex, key = e.key](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
            PartBytes got;
            std::vector<LoadedPart> made;
            for (const assets::HlodProxy& p : x->far_field) {
                LoadedPart& part = made.emplace_back(renderer);
                const std::vector<MeshStore::PreparedLod> lods = Renderer::proxy_levels(p);
                if (lods.empty()) continue;
                part.mesh = HeadReads::load_mesh(renderer.meshes(), key, batch, lods, wait);
                if (!part.mesh.valid()) return {};
                got.loaded += MeshStore::upload_bytes(lods);
            }
            for (assets::HlodProxy& p : x->far_field) p.vertices = {};
            x->made_far_field = std::move(made);
            return got;
        });
    }
    static std::uint64_t impostor_bytes(const ProjectImpostor& pi) {
        const assets::ImpostorTextures& t = pi.textures;
        return blob_bytes(t.albedo) + blob_bytes(t.normal) + blob_bytes(t.depth) + blob_bytes(t.surface) + blob_bytes(t.emission);
    }
    static std::uint64_t proxy_bytes(const assets::HlodProxy& p) { return p.vertices.size() * sizeof(GpuVertex) + p.indices.size() * sizeof(std::uint32_t); }

    // False without a picture, so the three below.
    static bool decode_post_texture(PreparedVolume::Tex& vt) {
        std::string ierr;
        const bool read = assets::decode_image(vt.raw, vt.img, ierr);
        vt.raw = {};
        if (!read) return false;
        if (vt.img.format != assets::PixelFormat::RGBA8 && !vt.lut) {
            assets::Image eight;
            if (!assets::to_rgba8(std::move(vt.img), eight, ierr)) return false;
            vt.img = std::move(eight);
        }
        vt.img.srgb = vt.srgb;
        vt.ok = true;
        vt.cpu_bytes = vt.img.pixels.size();
        return true;
    }
    bool decode_probe(PreparedProbe& pr) {
        std::string ierr;
        const bool read = assets::decode_image(pr.raw, pr.img, ierr);
        pr.raw = {};
        if (!read) return false;
        if (!pr.is_cubemap) {
            pr.ok = true;
            pr.cpu_bytes = pr.img.pixels.size();
            return true;
        }
        if (!assets::cube_faces(pr.img, pr.cube, pr.faces, ierr)) {
            tell_refused_cube("reflection probe cubemap", pr.path, pr.cube, pr.img, ierr);
            return false;
        }
        pr.ok = true;
        pr.img = {};
        for (const assets::Image& f : pr.faces) pr.cpu_bytes += f.pixels.size();
        return true;
    }
    static bool decode_cookie(PreparedLightCookie& lc) {
        std::string ierr;
        if (!lc.raw.empty() && !decode_light_cookie(lc.raw, lc.mips, ierr)) lc.mips.clear();
        lc.raw = {};
        for (const assets::Image& m : lc.mips) lc.cpu_bytes += m.pixels.size();
        return !lc.mips.empty();
    }
    static bool parse_profile(PreparedLightProfile& lp) {
        std::string ierr;
        if (!lp.parsed) {  // else the reader did, for a document asked for
            lp.parsed = assets::parse_light_profile(std::string_view(reinterpret_cast<const char*>(lp.raw.data()), lp.raw.size()), lp.path, lp.profile, ierr);
            if (!lp.parsed) core::emit(core::Severity::Error, "renderer", "light profile " + ierr);
        }
        lp.raw = {};
        return lp.parsed;
    }

    // A sky's picture decoded; false without one.
    bool decode_sky(PreparedSkyboxTex& st) {
        std::string ierr;
        const bool read = assets::decode_image(st.raw_bytes, st.image, ierr);
        st.raw_bytes = {};
        if (!read) return false;
        st.image.srgb = st.has_explicit_srgb ? (st.explicit_srgb && st.image.format == assets::PixelFormat::RGBA8) : (st.image.format == assets::PixelFormat::RGBA8);
        if (st.cube == assets::CubeMapping::None) {
            st.ok = true;
            st.cpu_bytes = st.image.pixels.size();
            return true;
        }
        if (!assets::cube_faces(st.image, st.cube, st.faces, ierr)) {
            tell_refused_cube("skybox texture", st.key, st.cube, st.image, ierr);
            return false;
        }
        st.is_cube = st.ok = true;
        st.image = {};
        for (const assets::Image& f : st.faces) st.cpu_bytes += f.pixels.size();
        return true;
    }

    void load_sky(Entry& e, const std::shared_ptr<assets::Database>& source) {
        for (PreparedSkyboxTex& st : e.skybox_textures) {
            if (st.raw_bytes.empty()) continue;
            load_part(e, source, &st, st.raw_bytes.size(), [this, p = &st](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
                if (!decode_sky(*p)) return {};
                const TextureStore& store = renderer.textures();
                TextureStore::TextureLevels from;
                if (!(p->is_cube ? store.levels_of(p->faces, from) : store.levels_of(p->image, false, from)) || !make(p->made, from, batch, wait)) return {0, p->cpu_bytes};
                p->image = {};
                p->faces = {};
                p->cpu_bytes = 0;
                return {p->made.bytes(), 0};
            });
        }
    }

    // An array's slices derived where the cache lacks them; false when one of them fails.
    bool make_slices(assets::Database& source, PreparedTerrainArray& ta) {
        for (const TerrainSlicePlan& sp : ta.slice_plans) {
            assets::TextureBlob blob;
            std::string derr;
            std::optional<DerivationScope> derivation;
            if (!source.derivations().has(sp.key)) derivation.emplace(derivations_running, derivations_started, derivations_ended);
            if (!derive_terrain_slice(source.derivations(), sp, blob, derr)) {
                core::emit(core::Severity::Warning, "renderer", "terrain slice " + sp.material_path + "#" + sp.array_kind + ": " + derr);
                ta.blobs.clear();
                break;
            }
            ta.blobs.push_back(std::move(blob));
        }
        ta.slice_plans.clear();
        for (const assets::TextureBlob& b : ta.blobs) ta.cpu_bytes += blob_bytes(b);
        return !ta.blobs.empty();
    }

    void load_terrain_arrays(Entry& e, const std::shared_ptr<assets::Database>& source) {
        for (PreparedTerrainArray& ta : e.terrain_arrays) {
            if (ta.pack_error) continue;
            std::uint64_t held = 0;
            for (const assets::TextureBlob& b : ta.blobs) held += blob_bytes(b);
            std::vector<core::Sha256> slices;
            for (const TerrainSlicePlan& sp : ta.slice_plans) slices.push_back(sp.key);
            load_part(e, source, &ta, held, [this, p = &ta, source](LoadUploads::Batch& batch, LoadUploads::Wait wait) -> PartBytes {
                if (!make_slices(*source, *p)) return {};
                const TextureStore& store = renderer.textures();
                TextureStore::TextureLevels from;
                if (!(p->kind == "holes" ? store.levels_of(p->blobs.front(), from) : store.levels_of(p->blobs, store.mip_limit(), from)) || !make(p->made, from, batch, wait)) return {0, p->cpu_bytes};
                drop_texels(p->blobs);
                p->cpu_bytes = 0;
                return {p->made.bytes(), 0};
            }, entry_files(*source, slices));
        }
    }

    // The loader threads load each texture nobody loads yet; the last one that ends, or this thread, goes on with the entry.
    void decode(Entry& e, const std::shared_ptr<assets::Database>& source) {
        const TextureStore& store = renderer.textures();
        assets::Image probe;
        probe.format = assets::PixelFormat::RGBA16;
        std::array<rhi::Format, 3> wide{};
        for (const std::uint32_t k : {0u, 1u, 2u}) { probe.channels = static_cast<std::uint8_t>(1u << k); wide[k] = store.staged_format(probe); }
        e.open_parts.store(1, std::memory_order_relaxed);
        if (e.light && e.kind == Kind::Mesh) load_mesh(e, source);
        if (e.light) {
            load_sky(e, source);
            load_terrain_arrays(e, source);
            if (e.sprite != nullptr) load_once(e, source, e.sprite, [this](SpritePage& p, assets::Database&, LoadUploads::Batch* batch, LoadUploads::Wait wait) { load_page(p, *batch, wait); });
            if (e.extra != nullptr) load_document(e, source);
        }
        for (const Texture& t : e.textures) {
            if (t.read == nullptr || !t.read->to_load) continue;
            load_once(e, source, t.read, [this, wide, source, pooled = e.pooled](TextureRead& r, assets::Database&, LoadUploads::Batch* batch, LoadUploads::Wait wait) { load_texture(r, source, wide, pooled, batch, wait); },
                      t.read->cached && !renderer.coarse_loading() ? entry_files(*source, {&t.read->cache_key, 1}) : std::vector<std::string>{}, e.gathers);
            if (e.hastened.load()) loaders.also(t.read.get(), {});
        }
        part_loaded(e, source);
    }

    // What several entries may wait for, by the first one's `work`; one more open part of `e`.
    template <class Shared, class Work> void load_once(Entry& e, const std::shared_ptr<assets::Database>& source, const std::shared_ptr<Shared>& what, Work work, std::vector<std::string> files = {}, const LoaderThreads::Gathers& of = {}) {
        bool first = false;
        std::call_once(what->load.once, [&] {
            first = true;
            {
                const std::lock_guard lock(mutex);
                ++loads;
            }
            loaders.run(what.get(), [this, r = what, held = source, work = std::move(work)](LoadUploads::Batch* batch, LoadUploads::Wait wait) mutable {
                if (stopping.load(std::memory_order_relaxed)) r->skipped = true;
                else work(*r, *held, batch, wait);
                r->load.end();
                r.reset();
                held.reset();
                const std::lock_guard lock(mutex);
                --loads;
                moved.notify_all();
                wake.notify_one();
            }, std::move(files), {}, nullptr, of);
        });
        if (!first && !what->load.ended()) loaders.also(what.get(), of);
        if (hurried_now.load(std::memory_order_relaxed)) loaders.first(what.get());
        e.open_parts.fetch_add(1, std::memory_order_relaxed);
        what->load.when_ended([this, &e, source] { part_loaded(e, source); });
    }

    // On whatever thread loaded the last of them.
    void part_loaded(Entry& e, const std::shared_ptr<assets::Database>& source) {
        if (e.open_parts.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        if (e.light) {
            e.held_model.reset();
            decoded(e, e.cpu_bytes);
            return;
        }
        decode_entry(e, source);
        const std::lock_guard lock(mutex);
        e.begun.store(true, std::memory_order_release);
        moved.notify_all();
    }

    // The last thing a loader or a decode job does with an entry.
    void decoded(Entry& e, std::uint64_t cpu_total) {
        e.cpu_bytes = cpu_total;
        {
            const std::lock_guard lock(mutex);
            if (cpu_total != 0) prepared->add(cpu_total);
            if (e.light) e.begun.store(true, std::memory_order_release);
            e.decoded.store(true, std::memory_order_release);
            moved.notify_all();
            wake.notify_one();
        }
    }

    void decode_entry(Entry& e, std::shared_ptr<assets::Database> source) {
        jobs::JobDesc job;
        job.name = "stream.assets.decode";
        job.subsystem = "renderer";
        job.signal = &e.done;
        job.background = true;
        Entry* p = &e;
        Impl* self = this;
        job.fn = [self, p, source = std::move(source)] {
            if (self->stopping.load(std::memory_order_relaxed)) { self->decoded(*p, 0); return; }  // the stream ends: nothing binds it any more
            std::uint64_t cpu_total = 0;
            if (p->kind == Kind::Sprite) {
                p->bytes = p->sprite != nullptr ? p->sprite->page.bytes : 0;
            } else if (p->kind == Kind::Mesh) {
                if (p->blobs.empty()) p->levels_later = self->later_levels(*source, *p);
                const auto origin = mesh_source(*source, p->id);
                for (assets::MeshPrimitive& prim : p->prims) p->blobs.push_back(p->levels_later ? assets::full_level(std::move(prim)) : self->derived_levels(*source, prim, p->model_hash));
                p->prims = {};
                for (const assets::MeshBlob& b : p->blobs) {
                    p->parts.push_back(MeshStore::prepare(b, p->head.reverse ? b.lods.size() - 1 : 0, origin));
                    const std::uint64_t bsz = MeshStore::upload_bytes(p->parts.back());
                    p->bytes += bsz;
                    cpu_total += bsz;
                }
                if (!p->need_skin && std::none_of(p->blobs.begin(), p->blobs.end(), shaped)) p->blobs.clear();
            } else if (p->kind == Kind::Skybox) {
                for (PreparedSkyboxTex& st : p->skybox_textures) {
                    if (st.raw_bytes.empty() || !self->decode_sky(st)) continue;
                    p->bytes += st.cpu_bytes;
                    cpu_total += st.cpu_bytes;
                }
            } else if (p->extra) {
                const auto more = [&](std::uint64_t held) { p->bytes += held; cpu_total += held; };
                for (PreparedVolume& pv : p->extra->volumes) for (PreparedVolume::Tex& vt : pv.textures) if (!vt.raw.empty() && decode_post_texture(vt)) more(vt.cpu_bytes);
                for (PreparedProbe& pr : p->extra->probes) if (!pr.raw.empty() && self->decode_probe(pr)) more(pr.cpu_bytes);
                for (PreparedLightCookie& lc : p->extra->light_cookies) if (decode_cookie(lc)) more(lc.cpu_bytes);
                for (PreparedLightProfile& lp : p->extra->light_profiles) (void)parse_profile(lp);
                for (std::size_t i = 0; i < p->extra->impostors.size(); ++i) more(p->extra->made_impostors[i].cpu_bytes = impostor_bytes(p->extra->impostors[i]));
            } else {
                for (PreparedTerrainArray& ta : p->terrain_arrays) {
                    if (ta.pack_error || !self->make_slices(*source, ta)) continue;
                    p->bytes += ta.cpu_bytes;
                    cpu_total += ta.cpu_bytes;
                }
                p->held_model.reset();
            }
            self->decoded(*p, cpu_total);
        };
        jobs::run(std::move(job));
    }

    // An entry's textures into the store, as much as the step has time for; true once all of them are. One that has none left to give marks it `lost`.
    bool upload_textures(Entry& e, std::uint64_t& spent, bool urgent) {
        TextureStore& textures = renderer.textures();
        for (; e.next_texture < e.textures.size(); ++e.next_texture) {
            Texture& t = e.textures[e.next_texture];
            TextureRead* r = t.read.get();
            if (r != nullptr && !r->pack_error.empty()) {
                core::emit(core::Severity::Error, "renderer", r->pack_error);
                continue;
            }
            const bool has_texels = r != nullptr && !r->taken && !r->skipped;
            const bool file = t.graph_slot_type != shadergraph::PropertyType::Texture2D || (r != nullptr && r->is_texture_file);
            const bool made = has_texels && r->made.valid();
            if (has_texels && !file && !made && !r->has_blob && r->mips.empty()) { without_texels(e, t); continue; }
            if (made && r->made.ticket.state() == UploadState::Failed) {
                if (!e.alone) { e.lost = true; return false; }
                core::emit(core::Severity::Error, "renderer", "texture " + t.key + ": the GPU did not take its texels");
                without_texels(e, t);
                continue;
            }
            std::string store_key = t.key;
            const bool held = (file ? textures.find(t.key) : find_material_texture(textures, t.key, t.spec.min_channels, store_key)) != 0;
            const bool replaced = held && outdated(e, store_key, t.path);
            if (held && !replaced) {
                e.uses.emplace_back(store_key, t.path);
                e.bytes += textures.image_bytes_of(store_key);
                if (r != nullptr) r->take(store_key);
                continue;
            }
            if (!has_texels) { e.lost = true; return false; }
            const std::uint64_t bytes = made ? 0 : file ? r->bytes : r->has_blob ? blob_bytes(r->blob) : textures.upload_bytes_for(r->mips);
            if (later(bytes, spent)) return false;
            if (made && !textures.takes(r->made)) { e.lost = true; return false; }
            e.uses.emplace_back(store_key, t.path);
            const std::vector<std::string> aliases = replaced ? set_aside(store_key) : std::vector<std::string>{};
            textures.set_touch_log(&e.touched);
            const auto from_derivation = [&](std::uint32_t index) {
                if (index != 0 && r->from_cache) ++textures.derived_stats().cache_hits;
                if (index != 0 && r->was_derived) ++textures.derived_stats().derived;
            };
            if (made && file && !fits(t.graph_slot_type, r->texture_file.kind)) {
                // a material's slot of another kind leaves it unbound
            } else if (made) {
                const std::uint64_t held_bytes = r->made.kept_bytes;
                loaders.uploads()->order_frame(r->made.ticket);
                const std::uint32_t index = textures.hand_over(store_key, std::move(r->made));
                from_derivation(index);
                if (file && index != 0) textures.set_sampler_settings(store_key, r->texture_file.sampler);
                e.bytes += held_bytes;
                handed_bytes += held_bytes;
            } else if (file) {
                upload_texture_file(t.key, t.graph_slot_type, r->texture_file);
            } else if (r->has_blob) {
                from_derivation(textures.add_derived(store_key, r->blob, std::move(r->level_source)));
            } else {
                if (urgent) (void)textures.add_mips(store_key, r->mips);
                else (void)textures.add_staged(store_key, r->mips);
            }
            textures.set_touch_log(nullptr);
            if (!r->head.sizes.empty()) textures.attach_head(store_key, std::move(r->head));
            if (!file) textures.set_sampler_settings(store_key, t.import.sampler);
            texture_added(e, store_key, t.path, replaced, aliases);
            e.bytes += r->bytes;
            r->take(store_key);
            spent += bytes;
        }
        return true;
    }

    static bool fits(shadergraph::PropertyType slot, assets::TextureFile::Kind kind) {
        return (slot == shadergraph::PropertyType::Texture2D && kind == assets::TextureFile::Kind::Texture2D) ||
               (slot == shadergraph::PropertyType::Texture3D && kind == assets::TextureFile::Kind::Texture3D) || (slot == shadergraph::PropertyType::Cubemap && kind == assets::TextureFile::Kind::Cube);
    }
    void upload_texture_file(const std::string& key, shadergraph::PropertyType slot, const assets::TextureFile& file) {
        TextureStore& textures = renderer.textures();
        std::uint32_t added = 0;
        if (slot == shadergraph::PropertyType::Texture2D && file.packed()) added = textures.add_packed(key, file);
        else if (slot == shadergraph::PropertyType::Texture3D && file.kind == assets::TextureFile::Kind::Texture3D) {
            added = textures.add_volume(key, file.width, file.height, file.depth, file.rgba8, file.srgb);
        } else if (slot == shadergraph::PropertyType::Cubemap && file.kind == assets::TextureFile::Kind::Cube) {
            std::array<assets::Image, 6> faces;
            for (std::uint32_t f = 0; f < 6; ++f) faces[f] = assets::texture_file_face(file, f);
            added = textures.add_cube(key, faces);
        }
        if (added != 0) textures.set_sampler_settings(key, file.sampler);
    }

    // The sinks' textures by their ids, each asset the owner of what the upload added for it.
    void bind_sink_textures(Entry& e, Renderer::AssetOwner owner) {
        TextureStore& textures = renderer.textures();
        for (const SinkTextures& s : e.extra->sink_textures) {
            TextureStore::TouchLog log;
            textures.set_touch_log(&log);
            for (const SinkTextures::Named& n : s.textures) {
                std::string store_key = n.reference;
                if ((n.flat ? find_material_texture(textures, n.reference, 4, store_key) : textures.find(n.reference)) == 0) continue;
                renderer.bind_asset_texture(n.id, store_key);
                if (s.owner_asset == 0) renderer.pin_texture(store_key);
                if (std::find(e.touched.added.begin(), e.touched.added.end(), store_key) != e.touched.added.end()) log.added.push_back(store_key);
            }
            textures.set_touch_log(nullptr);
            if (s.owner_asset == 0) continue;
            renderer.own_asset(s.owner_asset, owner);
            renderer.own_asset_textures(s.owner_asset, log, owner);
        }
        e.extra->sink_textures.clear();
    }

    // An awaited scene's far-field set; the one the renderer holds stays while its cells are the same.
    bool upload_far_field(Entry& e, Renderer::AssetOwner owner, std::uint64_t& spent) {
        PreparedExtraDoc& ex = *e.extra;
        if (ex.asked == nullptr || !ex.asked->far_field || ex.part == DocumentPart::First || ex.far_field_done) return true;  // the rest reads the set
        const std::string set = "scene:" + ex.asked->scene;
        std::vector<core::Sha256> cells;
        std::uint64_t bytes = 0;
        for (const assets::HlodProxy& p : ex.far_field) {
            cells.push_back(p.digest);
            if (ex.made_far_field.empty()) bytes += proxy_bytes(p);
        }
        if (cells.empty()) {
            // a set that did not load leaves the last one, one baked to no cell takes it away
            if (!ex.far_field_failed) { renderer.remove_hlod_proxies(set); far_fields.erase(set); }
            ex.far_field_done = true;
            return true;
        }
        if (const auto it = far_fields.find(set); it != far_fields.end() && it->second == cells && renderer.has_hlod_proxies(set)) {
            renderer.own_hlod_set(ex.asked->scene, set, owner);
            ex.far_field_done = true;
            return true;
        }
        if (later(bytes, spent)) return false;
        if (std::ranges::any_of(ex.made_far_field, [](const LoadedPart& p) { return p.mesh.valid() && !p.good(); })) { e.lost = true; return false; }
        Renderer::MadeProxy made;
        if (!ex.made_far_field.empty()) made = [&](std::size_t i, std::string_view key) { return take_mesh(key, ex.made_far_field[i]); };
        std::string why;
        if (renderer.add_hlod_proxies(set, ex.far_field, why, made)) {
            renderer.own_hlod_set(ex.asked->scene, set, owner);
            far_fields[set] = std::move(cells);
        } else {
            far_fields.erase(set);
            core::emit(core::Severity::Warning, "renderer", "scene " + ex.asked->scene + ": far field: " + why);
        }
        spent += bytes;
        ex.far_field_done = true;
        return true;
    }

    // Whether what the frame copies itself waits for the next step; the first part of a step never does.
    [[nodiscard]] bool later(std::uint64_t bytes, std::uint64_t spent) const { return bytes != 0 && spent != 0 && platform::monotonic_ns() >= until; }

    // Into the stores, as much as the step has time for; true once the asset is bound whole. `urgent` drains whatever it lasts and waits for no pipeline.
    template <class Fn> static void each_ticket(const Entry& e, const Fn& fn) {
        for (const LoadedPart& p : e.made) { fn(p.mesh.ticket); fn(p.skin.ticket); }
        for (const Texture& t : e.textures) if (t.read != nullptr && !t.read->taken) fn(t.read->made.ticket);
        for (const PreparedSkyboxTex& st : e.skybox_textures) fn(st.made.ticket());
        for (const PreparedTerrainArray& ta : e.terrain_arrays) fn(ta.made.ticket());
        if (e.sprite != nullptr) fn(e.sprite->made.ticket());
        if (e.extra == nullptr) return;
        for (const PreparedVolume& pv : e.extra->volumes) for (const PreparedVolume::Tex& vt : pv.textures) fn(vt.made.ticket());
        for (const PreparedProbe& pr : e.extra->probes) fn(pr.made.ticket());
        for (const PreparedLightCookie& lc : e.extra->light_cookies) fn(lc.made.ticket());
        for (const PreparedLightProfile& lp : e.extra->light_profiles) fn(lp.made.ticket());
        for (const MadeImpostor& mi : e.extra->made_impostors) for (const MadeTexture& t : mi.arrays) fn(t.ticket());
        for (const LoadedPart& p : e.extra->made_far_field) fn(p.mesh.ticket);
    }
    // The owner's thread: whether the copies of a loaded entry's parts are through, which reached the device or failed.
    [[nodiscard]] static bool copies_ended(const Entry& e) {
        bool ended = true;
        each_ticket(e, [&ended](const LoadUploads::Ticket& t) { ended = ended && t.ended(); });
        return ended;
    }
    // Its copies are through and one of them failed: it is read again and holds back whatever goes in with it.
    [[nodiscard]] static bool copies_failed(const Entry& e) { return e.kind == Kind::Mesh && !std::ranges::all_of(e.made, &LoadedPart::good); }
    // Under the mutex: the changed models that are not there as a whole, once `posed` also those whose poses did not go over.
    [[nodiscard]] std::vector<std::uint64_t> models_open(bool posed) const {
        std::vector<std::uint64_t> open;
        if (std::ranges::none_of(uploads, [](const Entry* e) { return e->model != 0; })) return open;
        for (const auto& [id, e] : entries) {
            // what another stream loads it hands over itself
            if (e->model == 0 || is_bound(e->stage) || e->waits_for_other || (e->refs == 0 && !e->scene_owned)) continue;
            if (!e->loaded() || !copies_ended(*e) || copies_failed(*e) || held_back(*e) || (posed && e->publish)) open.push_back(e->model);
        }
        return open;
    }
    void wait_copies(const Entry& e) { each_ticket(e, [this](const LoadUploads::Ticket& t) { loaders.wait(t); }); }
    std::uint64_t upload_batch(bool urgent, std::uint64_t spent = 0);

    // The owner's thread: into the stores, no byte moved.
    [[nodiscard]] bool lost(const MadeTexture& made) const {
        return made.valid() && (made.ticket().state() != UploadState::Done || !renderer.textures().takes(made.texture()));
    }
    // The bind that follows takes it instead of its texels, which are gone; upload_one's caller withdraws what none took.
    void offer(std::string_view key, MadeTexture& made) {
        if (!made.valid()) return;
        handed_bytes += made.bytes();
        loaders.uploads()->order_frame(made.ticket());
        renderer.textures().offer(key, made.take());
    }
    [[nodiscard]] MeshHandle take_mesh(std::string_view key, LoadedPart& part) {
        loaders.uploads()->order_frame(part.mesh.ticket);
        return renderer.meshes().hand_over(key, std::move(part.mesh));
    }
    void take_skin(std::uint64_t part_key, LoadedPart& part) {
        if (!part.skin.valid()) return;
        loaders.uploads()->order_frame(part.skin.ticket);
        (void)renderer.hand_over_skin(part_key, std::move(part.skin));
    }

    bool upload_one(Entry& e, std::uint64_t& spent, bool urgent) {
        const Renderer::AssetOwner owner = e.scene_owned ? Renderer::AssetOwner::Scenes : Renderer::AssetOwner::Streamed;
        if (e.stage == Stage::Synchronous) {
            unbind_replaced(e);
            if (e.kind != Kind::DefaultMaterial) {
                const std::string detail = e.material_error.empty() || e.material_error == "material asset missing" ? std::string(")") : ", " + e.material_error + ")";
                core::emit(core::Severity::Warning, "renderer", "streamed asset " + e.key + ": material asset missing: " + e.key + " (expected " + e.expected + detail);
            }
            renderer.own_asset(e.id, owner, {e.key});
            renderer.bind_material(e.id, renderer.materials().default_material());
            e.ours = !e.scene_owned && renderer.streamed_asset(e.id);
            ++c.synchronous;
            return true;
        }
        if (e.kind == Kind::Sprite) {
            const std::uint64_t bytes = e.sprite != nullptr && e.sprite->has_texels ? e.bytes : 0;
            if (later(bytes, spent)) return false;
            if (e.sprite != nullptr && bytes == 0 && renderer.textures().find(e.sprite->page.texture_key) == 0) {
                if (!e.sprite->made.valid() || lost(e.sprite->made)) { e.lost = true; return false; }
                offer(e.sprite->page.texture_key, e.sprite->made);
            }
            { const std::lock_guard lock(mutex); e.replace = false; }  // the page takes its new content whole
            std::string serr;
            if (e.sprite == nullptr || !upload_sprite_page(renderer, e.sprite->page, owner, e.id, serr)) core::emit(core::Severity::Warning, "renderer", "streamed sprite " + e.key + ": " + serr);
            e.sprite.reset();
            e.ours = !e.scene_owned && renderer.streamed_asset(e.id);
            spent += bytes;
            return true;
        }
        if (e.waits_for_other) {
            if (!renderer.mesh_parts_bound(e.id) || (e.need_skin && !renderer.has_skin(e.id))) { e.lost = true; return false; }
            if (e.scene_owned) (void)renderer.own_bound_for_scenes(e.id);
            else renderer.own_asset(e.id, owner);
            e.ours = !e.scene_owned && renderer.streamed_asset(e.id);
            return true;
        }
        if (e.kind == Kind::Mesh) {
            if (!e.replace && renderer.mesh_parts_bound(e.id) && (!e.need_skin || renderer.has_skin(e.id)) && !renderer.streamed_asset(e.id)) {
                if (e.scene_owned) {
                    std::vector<std::string> part_keys;
                    for (std::uint32_t p = 0; p < renderer.mesh_part_count(e.id); ++p) part_keys.push_back(p == 0 ? e.key : e.key + "#" + std::to_string(p));
                    renderer.own_asset(e.id, Renderer::AssetOwner::Scenes, std::move(part_keys));
                }
                if (e.cpu_bytes != 0) { const std::lock_guard lock(mutex); sub_prepared_bytes(e.cpu_bytes); e.cpu_bytes = 0; }
                e.parts = {};
                e.blobs = {};
                e.made.clear();
                return true;
            }
            if (copies_failed(e)) {  // read once more, the frame's upload fills it then
                e.made.clear();
                e.lost = true;
                return false;
            }
            if (e.made.empty() && later(e.bytes, spent)) return false;
            unbind_replaced(e);
            std::vector<std::uint32_t> indices;
            std::vector<std::string> keys;
            for (std::size_t p = 0; p < e.parts.size(); ++p) {
                keys.push_back(p == 0 ? e.key : e.key + "#" + std::to_string(p));
                indices.push_back(renderer.meshes().add_prepared(keys.back(), e.parts[p]));
                if (p < e.blobs.size() && ((e.need_skin && e.skin_ok) || (!e.blobs[p].lods.empty() && !e.blobs[p].lods.front().mesh.shapes.empty()))) {
                    (void)renderer.bind_skin(mesh_part_key(e.id, static_cast<std::uint32_t>(p)), e.blobs[p], e.skin.inverse_bind);
                }
            }
            for (std::size_t p = 0; p < e.made.size(); ++p) {
                keys.push_back(p == 0 ? e.key : e.key + "#" + std::to_string(p));
                indices.push_back(take_mesh(keys.back(), e.made[p]));
                take_skin(mesh_part_key(e.id, static_cast<std::uint32_t>(p)), e.made[p]);
            }
            renderer.bind_mesh_parts(e.id, indices);
            renderer.bind_mesh(e.id, renderer.meshes().find(e.key));
            if (e.levels_later) renderer.want_levels({e.id, e.model_hash, std::move(indices), 0, {}, e.head.reverse});
            renderer.own_asset(e.id, owner, std::move(keys));
            if (e.made.empty()) spent += e.bytes;
            else handed_bytes += e.bytes;
            e.parts = {};
            e.blobs = {};
            e.made.clear();
            if (e.cpu_bytes != 0) { const std::lock_guard lock(mutex); sub_prepared_bytes(e.cpu_bytes); e.cpu_bytes = 0; }
            e.ours = !e.scene_owned;
            return true;
        }
        if (e.kind == Kind::Skybox) {
            if (!e.replace && renderer.skybox_bound(e.id) && !renderer.streamed_asset(e.id)) {
                if (e.scene_owned) renderer.own_asset(e.id, Renderer::AssetOwner::Scenes);
                if (e.cpu_bytes != 0) { const std::lock_guard lock(mutex); sub_prepared_bytes(e.cpu_bytes); e.cpu_bytes = 0; }
                e.skybox_textures.clear();
                return true;
            }
            TextureStore& textures = renderer.textures();
            for (; e.next_skybox_tex < e.skybox_textures.size(); ++e.next_skybox_tex) {
                PreparedSkyboxTex& st = e.skybox_textures[e.next_skybox_tex];
                if (st.has_sampler) textures.set_sampler_settings(st.key, st.sampler);
                const bool held = textures.find(st.key) != 0, replaced = held && outdated(e, st.key, st.key);
                if (replaced && !st.ok && st.gone) texture_gone(e, st.key, st.key);
                if (!st.ok || (held && !replaced)) {
                    if (st.cpu_bytes != 0) {
                        const std::lock_guard lock(mutex);
                        sub_prepared_bytes(st.cpu_bytes);
                        e.cpu_bytes = e.cpu_bytes >= st.cpu_bytes ? e.cpu_bytes - st.cpu_bytes : 0;
                        st.cpu_bytes = 0;
                    }
                    st.image = {}; st.faces = {};
                    continue;
                }
                const std::uint64_t bytes = st.cpu_bytes;
                if (later(bytes, spent)) return false;
                if (lost(st.made)) { e.lost = true; return false; }
                const std::vector<std::string> aliases = replaced ? set_aside(st.key) : std::vector<std::string>{};
                textures.set_touch_log(&e.touched);
                offer(st.key, st.made);
                if (st.is_cube) (void)textures.add_cube(st.key, st.faces);
                else (void)textures.add_image(st.key, st.image);
                textures.set_touch_log(nullptr);
                texture_added(e, st.key, st.key, replaced, aliases);
                st.image = {}; st.faces = {};
                if (st.cpu_bytes != 0) {
                    const std::lock_guard lock(mutex);
                    sub_prepared_bytes(st.cpu_bytes);
                    e.cpu_bytes = e.cpu_bytes >= st.cpu_bytes ? e.cpu_bytes - st.cpu_bytes : 0;
                    st.cpu_bytes = 0;
                }
                spent += bytes;
            }
            { const std::lock_guard lock(mutex); e.replace = false; }
            renderer.bind_skybox(e.id, std::move(e.skybox));
            renderer.own_asset(e.id, owner);
            renderer.own_asset_textures(e.id, e.touched, owner);
            if (e.cpu_bytes != 0) { const std::lock_guard lock(mutex); sub_prepared_bytes(e.cpu_bytes); e.cpu_bytes = 0; }
            e.skybox_textures.clear();
            e.ours = !e.scene_owned;
            return true;
        }
        if (e.extra) {
            PreparedExtraDoc& ex = *e.extra;
            TextureStore& textures = renderer.textures();
            if (!ex.targets_done) {
                for (const PreparedRenderTarget& rt : ex.render_targets) {
                    if (renderer.render_texture_size(rt.id)[0] != 0) continue;
                    if (renderer.bind_render_texture(rt.id, rt.w, rt.h, rt.format)) {
                        (void)renderer.alias_render_texture(rt.id, rt.path);
                        (void)renderer.alias_render_texture(rt.id, rt.ref);
                    }
                }
                ex.targets_done = true;
            }
            if (!ex.shapes_done) {
                for (const PreparedShapeMesh& sm : ex.shape_meshes) {
                    for (const MeshPrimitiveSink sink : mesh_primitive_sinks()) sink(sm.id, sm.prim);
                }
                ex.shape_meshes.clear();
                for (auto& cloth : ex.cloth) renderer.bind_cloth(std::move(cloth));
                ex.cloth.clear();
                ex.shapes_done = true;
            }
            for (; ex.next_vol < ex.volumes.size(); ++ex.next_vol) {
                PreparedVolume& pv = ex.volumes[ex.next_vol];
                std::uint64_t need = 0;
                for (const PreparedVolume::Tex& vt : pv.textures) if (vt.ok && (renderer.post_texture_binding(vt.key) == nullptr || outdated(e, vt.key, vt.path))) need += vt.cpu_bytes;
                if (later(need, spent)) return false;
                if (std::ranges::any_of(pv.textures, [this](const PreparedVolume::Tex& vt) { return lost(vt.made); })) { e.lost = true; return false; }
                if (ex.asked != nullptr) (void)renderer.volumes().bind_read_profile(pv.profile_id, pv.profile, ex.asked->profiles);
                else if (e.replace) (void)renderer.volumes().bind_read_profile(pv.profile_id, pv.profile, e.profile_at);
                else renderer.volumes().bind_profile(pv.profile_id, pv.profile);
                TextureStore::TouchLog touched;
                for (PreparedVolume::Tex& vt : pv.textures) {
                    if (renderer.post_texture_binding(vt.key) != nullptr) touched.read.push_back(vt.key);
                    const bool replaced = textures.find(vt.key) != 0 && outdated(e, vt.key, vt.path);
                    if (replaced && !vt.ok && vt.gone) texture_gone(e, vt.key, vt.path);
                    if (vt.ok && (replaced || renderer.post_texture_binding(vt.key) == nullptr)) {
                        const std::vector<std::string> aliases = replaced ? set_aside(vt.key) : std::vector<std::string>{};
                        textures.set_touch_log(&touched);
                        offer(vt.key, vt.made);
                        const std::uint32_t index = vt.img.format == assets::PixelFormat::RGBA8 ? textures.add_rgba8(vt.key, vt.img.width, vt.img.height, vt.img.pixels, vt.srgb) : textures.add_image(vt.key, vt.img, true);
                        textures.set_touch_log(nullptr);
                        renderer.bind_post_texture(vt.key, index, vt.img.width, vt.img.height);
                        texture_added(e, vt.key, vt.path, replaced, aliases);
                        spent += vt.cpu_bytes;
                    }
                    if (vt.cpu_bytes != 0) {
                        const std::lock_guard lock(mutex);
                        sub_prepared_bytes(vt.cpu_bytes);
                        e.cpu_bytes = e.cpu_bytes >= vt.cpu_bytes ? e.cpu_bytes - vt.cpu_bytes : 0;
                        vt.cpu_bytes = 0;
                    }
                    vt.img = {};
                }
                renderer.own_asset(pv.profile_id, owner);
                renderer.own_asset_textures(pv.profile_id, touched, owner);
            }
            for (; ex.next_probe < ex.probes.size(); ++ex.next_probe) {
                PreparedProbe& pr = ex.probes[ex.next_probe];
                if (pr.ok && later(pr.cpu_bytes, spent)) return false;
                if (lost(pr.made)) { e.lost = true; return false; }
                if (pr.ok) {
                    e.unread_pictures &= static_cast<std::uint8_t>(~(pr.is_cubemap ? Renderer::kProbeCubePart : Renderer::kProbeFacesPart));
                    if (pr.is_cubemap) {
                        const bool held = textures.find(pr.path) != 0, replaced = held && outdated(e, pr.path, pr.path);
                        const std::vector<std::string> aliases = replaced ? set_aside(pr.path) : std::vector<std::string>{};
                        TextureStore::TouchLog touched;
                        textures.set_touch_log(&touched);
                        offer(pr.path, pr.made);
                        const bool added = textures.add_cube(pr.path, pr.faces) != 0;
                        textures.set_touch_log(nullptr);
                        if (!held || replaced) texture_added(e, pr.path, pr.path, replaced, aliases);
                        if (added) {
                            renderer.bind_reflection_cubemap(pr.asset_id, pr.path);
                            renderer.own_asset(pr.asset_id, owner);
                            renderer.own_asset_textures(pr.asset_id, touched, owner);
                        }
                    } else {
                        renderer.bind_reflection_probe_faces(pr.asset_id, std::move(pr.img));
                        renderer.own_asset(pr.asset_id, owner);
                    }
                    spent += pr.cpu_bytes;
                }
                if (pr.cpu_bytes != 0) {
                    const std::lock_guard lock(mutex);
                    sub_prepared_bytes(pr.cpu_bytes);
                    e.cpu_bytes = e.cpu_bytes >= pr.cpu_bytes ? e.cpu_bytes - pr.cpu_bytes : 0;
                    pr.cpu_bytes = 0;
                }
                pr.img = {}; pr.faces = {};
            }
            for (; ex.next_light_cookie < ex.light_cookies.size(); ++ex.next_light_cookie) {
                PreparedLightCookie& lc = ex.light_cookies[ex.next_light_cookie];
                if (later(lc.cpu_bytes, spent)) return false;
                if (lost(lc.made)) { e.lost = true; return false; }
                if (!lc.mips.empty()) {
                    offer(light_cookie_key(lc.path), lc.made);
                    e.unread_pictures &= static_cast<std::uint8_t>(~Renderer::kLightCookiePart);
                    replace_lamp_texture(e, light_cookie_key(lc.path), lc.path, [&] { (void)bind_light_cookie(renderer, lc.asset_id, lc.path, lc.mips, owner); });
                    spent += lc.cpu_bytes;
                }
                if (lc.cpu_bytes != 0) {
                    const std::lock_guard lock(mutex);
                    sub_prepared_bytes(lc.cpu_bytes);
                    e.cpu_bytes = e.cpu_bytes >= lc.cpu_bytes ? e.cpu_bytes - lc.cpu_bytes : 0;
                    lc.cpu_bytes = 0;
                }
                lc.mips = {};
            }
            for (; ex.next_light_profile < ex.light_profiles.size(); ++ex.next_light_profile) {
                PreparedLightProfile& lp = ex.light_profiles[ex.next_light_profile];
                if (lost(lp.made)) { e.lost = true; return false; }
                if (lp.parsed) {
                    offer(light_profile_key(lp.path), lp.made);
                    e.unread_pictures &= static_cast<std::uint8_t>(~Renderer::kLightProfilePart);
                    replace_lamp_texture(e, light_profile_key(lp.path), lp.path, [&] { (void)bind_light_profile(renderer, lp.asset_id, lp.path, lp.profile, owner); });
                }
                lp.profile = {};
            }
            for (; ex.next_impostor < ex.impostors.size(); ++ex.next_impostor) {
                ProjectImpostor& pi = ex.impostors[ex.next_impostor];
                MadeImpostor& made = ex.made_impostors[ex.next_impostor];
                const std::uint64_t ibytes = made.cpu_bytes;
                if (later(ibytes, spent)) return false;
                if (std::ranges::any_of(made.arrays, [this](const MadeTexture& t) { return lost(t); })) { e.lost = true; return false; }
                const std::string ikey = "impostor/" + pi.texture_derivation.hex();
                for (std::uint32_t k = 0; k < Renderer::kImpostorArrays; ++k) offer(Renderer::impostor_array_key(ikey, k), made.arrays[k]);
                const std::uint32_t material = renderer.add_impostor(ikey, pi.blob, pi.textures, &pi.source);
                if (material != 0xFFFFFFFFu) {
                    renderer.bind_impostor(pi.key, material);
                    renderer.own_impostor(std::strtoull(pi.mesh.c_str(), nullptr, 16), pi.key, ikey, owner);
                }
                if (ibytes != 0) {
                    const std::lock_guard lock(mutex);
                    sub_prepared_bytes(ibytes);
                    e.cpu_bytes = e.cpu_bytes >= ibytes ? e.cpu_bytes - ibytes : 0;
                }
                pi.textures = assets::ImpostorTextures{};
                spent += ibytes;
            }
            if (!upload_textures(e, spent, urgent)) return false;
            bind_sink_textures(e, owner);
            if (!upload_far_field(e, owner, spent)) return false;
            // a changed file that gives a probe or a lamp nothing any more
            for (const Renderer::AssetPart part : {Renderer::kProbeFacesPart, Renderer::kProbeCubePart, Renderer::kLightCookiePart, Renderer::kLightProfilePart})
                if ((e.unread_pictures & part) != 0) renderer.unbind_asset_part(e.asset, part);
            if (e.kind == Kind::Environment && !e.textures.empty()) renderer.own_asset_textures(e.asset, e.touched, owner);
            e.textures = {};
            if (e.cpu_bytes != 0) { const std::lock_guard lock(mutex); sub_prepared_bytes(e.cpu_bytes); e.cpu_bytes = 0; }
            { const std::lock_guard lock(mutex); e.replace = false; }
            if (e.document != 0) {
                const std::lock_guard lock(mutex);
                c.document_items_read += ex.brought.size();
                c.document_items_held += ex.passed.size();
                for (auto& [item, from] : ex.brought) if (still_bound(item, from)) held_items.insert_or_assign(item, std::move(from));
                ex.brought.clear();
            }
            if (e.document == 0) e.extra.reset();
            e.ours = !e.scene_owned && (e.kind != Kind::Environment || renderer.streamed_asset(e.asset != 0 ? e.asset : e.id));
            return true;
        }
        const bool already_mat = renderer.materials().find(e.key) != 0xFFFFFFFFu || renderer.decal_materials().find(e.key) != 0xFFFFFFFFu;
        if (!e.replace && already_mat && !renderer.streamed_asset(e.id)) {
            if (e.scene_owned) renderer.own_asset(e.id, Renderer::AssetOwner::Scenes, {e.key});
            if (e.cpu_bytes != 0) { const std::lock_guard lock(mutex); sub_prepared_bytes(e.cpu_bytes); e.cpu_bytes = 0; }
            e.textures = {};
            e.terrain_arrays.clear();
            return true;
        }
        // a replaced material keeps its binding and its textures until every new texture is in
        TextureStore& textures = renderer.textures();
        if (e.terrain_pack_error) {
            core::emit(core::Severity::Error, "renderer", e.terrain_pack_error_text);
            e.terrain_arrays.clear();
            e.textures.clear();
        }
        for (; e.next_terrain_array < e.terrain_arrays.size(); ++e.next_terrain_array) {
            PreparedTerrainArray& ta = e.terrain_arrays[e.next_terrain_array];
            if (ta.pack_error) {
                core::emit(core::Severity::Error, "renderer", ta.pack_error_text);
                continue;
            }
            if (ta.blobs.empty()) continue;
            const std::string akey = e.key + "#" + ta.kind;
            const bool replaced = textures.find(akey) != 0;
            if (replaced && !e.replace) {
                if (ta.cpu_bytes != 0) {
                    const std::lock_guard lock(mutex);
                    sub_prepared_bytes(ta.cpu_bytes);
                    e.cpu_bytes = e.cpu_bytes >= ta.cpu_bytes ? e.cpu_bytes - ta.cpu_bytes : 0;
                    ta.cpu_bytes = 0;
                }
                ta.blobs.clear();
                ta.made.give_up();
                continue;
            }
            const std::uint64_t bytes = ta.cpu_bytes;
            if (later(bytes, spent)) return false;
            if (lost(ta.made)) { e.lost = true; return false; }
            const std::vector<std::string> aliases = replaced ? set_aside(akey) : std::vector<std::string>{};
            textures.set_touch_log(&e.touched);
            offer(akey, ta.made);
            if (ta.kind == "holes") (void)textures.add_derived(akey, ta.blobs[0]);
            else (void)textures.add_encoded_array(akey, ta.blobs);
            textures.set_touch_log(nullptr);
            texture_added(e, akey, {}, replaced, aliases);
            ta.blobs.clear();
            if (ta.cpu_bytes != 0) {
                const std::lock_guard lock(mutex);
                sub_prepared_bytes(ta.cpu_bytes);
                e.cpu_bytes = e.cpu_bytes >= ta.cpu_bytes ? e.cpu_bytes - ta.cpu_bytes : 0;
                ta.cpu_bytes = 0;
            }
            spent += bytes;
        }
        if (!upload_textures(e, spent, urgent)) return false;
        std::map<std::string, MaterialTextureImport, std::less<>> imports;
        for (const Texture& t : e.textures) imports[t.key] = t.import;
        const MaterialTextureImportLoader load_import = [&imports](const std::string& reference, MaterialTextureImport& out) {
            const auto it = imports.find(reference);
            if (it == imports.end()) return false;
            out = it->second;
            return true;
        };
        const MaterialTextureLoader none = [](const std::string&, assets::Image&) { return false; };
        std::vector<std::string> issues;
        if (e.kind == Kind::GraphMaterial && !e.prepared_graph.ok) e.missed = true;
        if (e.diffusion) {
            e.diffusion->bind(renderer);
            e.diffusion.reset();
        }
        if (e.replace && !urgent && recorded && renderer.threaded_pipelines() && !made_ahead(e, load_import)) return false;
        if (!e.ahead.empty()) { drop_ahead(e.ahead); e.ahead.clear(); }  // bound now, whether its pipelines are made or not
        unbind_replaced(e);
        textures.set_touch_log(&e.touched);
        if (e.kind == Kind::GraphMaterial) {
            GraphMaterialLayout layout;
            const std::uint32_t index = commit_graph_material(renderer.materials(), textures, e.prepared_graph, none, issues, load_import, &layout);
            textures.set_touch_log(nullptr);
            for (const std::string& i : issues) core::emit(core::Severity::Warning, "renderer", "streamed graph material " + e.key + ": " + i);
            if (e.prepared_graph.source) renderer.bind_graph_material_asset(e.id, e.prepared_graph.source, e.prepared_graph.material, e.key, index, std::move(layout), e.material_content);
            renderer.own_asset_textures(e.id, e.touched, owner);
            renderer.own_asset(e.id, owner, {e.key});
            renderer.bind_material(e.id, index == 0xFFFFFFFFu ? renderer.materials().default_material() : index);
        } else if (e.material.family() == MaterialFamily::Decal) {
            const std::uint32_t di = add_decal_material_asset(renderer.decal_materials(), textures, e.key, e.material, none, issues, load_import);
            textures.set_touch_log(nullptr);
            for (const std::string& i : issues) core::emit(core::Severity::Warning, "renderer", "streamed decal material " + e.key + ": " + i);
            renderer.own_asset_textures(e.id, e.touched, owner);
            renderer.own_asset(e.id, owner, {e.key});
            if (di != 0xFFFFFFFFu) renderer.bind_decal_material(e.id, di);
        } else {
            const std::uint32_t index = add_material_asset(renderer.materials(), textures, e.key, e.material, none, issues, {}, load_import, {}, e.terrain_pack_error);
            textures.set_touch_log(nullptr);
            for (const std::string& i : issues) core::emit(core::Severity::Warning, "renderer", "streamed material " + e.key + ": " + i);
            for (const std::string& i : e.model_mat_issues) core::emit(core::Severity::Warning, "renderer", "material " + e.model_mat_label + " approximated: " + i);
            renderer.bind_material_asset(e.id, e.key, e.material, e.material_content);
            renderer.own_asset_textures(e.id, e.touched, owner);
            renderer.own_asset(e.id, owner, {e.key});
            renderer.bind_material(e.id, index == 0xFFFFFFFFu ? renderer.materials().default_material() : index);
        }
        if (e.cpu_bytes != 0) { const std::lock_guard lock(mutex); sub_prepared_bytes(e.cpu_bytes); e.cpu_bytes = 0; }
        e.textures = {};
        e.terrain_arrays.clear();
        e.ours = !e.scene_owned;
        return true;
    }

    // Whether the replacing material can draw at once; until then it waits under a key of its own and the replaced one draws.
    bool made_ahead(Entry& e, const MaterialTextureImportLoader& load_import) {
        MaterialStore& materials = renderer.materials();
        const bool graph = e.kind == Kind::GraphMaterial;
        if (graph ? !e.prepared_graph.ok : e.material.family() != MaterialFamily::Surface && e.material.family() != MaterialFamily::Particles) return true;
        if (e.ahead.empty()) {
            const std::uint32_t drawn = renderer.bound_material(e.id);
            if (drawn == 0xFFFFFFFFu || materials.record(drawn) == nullptr) return true;
            e.ahead = e.key + "#ahead";
            const MaterialTextureLoader none = [](const std::string&, assets::Image&) { return false; };
            std::vector<std::string> issues;  // the binding names them
            std::uint32_t index = 0;
            if (graph) {
                PreparedGraphMaterial next = e.prepared_graph;
                next.key = e.ahead;
                index = commit_graph_material(materials, renderer.textures(), next, none, issues, load_import);
            } else {
                index = add_material_asset(materials, renderer.textures(), e.ahead, e.material, none, issues, {}, load_import, {}, e.terrain_pack_error);
            }
            if (index == 0xFFFFFFFFu || materials.find(e.ahead) != index) { drop_ahead(e.ahead); e.ahead.clear(); return true; }
            renderer.make_ahead(index, drawn);
            return false;
        }
        if (!renderer.made_ahead(materials.find(e.ahead))) return false;
        drop_ahead(e.ahead);
        e.ahead.clear();
        return true;
    }
    void drop_ahead(const std::string& key) {
        if (const std::uint32_t index = renderer.materials().find(key); index != 0xFFFFFFFFu) { renderer.end_ahead(index); (void)renderer.materials().remove(key); }
    }

    // Under the mutex: decrements every prefab group waiting on `e`, collecting groups that reached zero.
    void complete_prefab_groups_locked(Entry& e, std::vector<std::uint64_t>& done_groups) {
        if (g_hold_prefab_commits.load(std::memory_order_relaxed)) {
            e.prefab_groups.clear();
            return;
        }
        for (const std::uint64_t gid : e.prefab_groups) {
            const auto git = prefab_groups.find(gid);
            if (git == prefab_groups.end()) continue;
            if (git->second.remaining > 0) --git->second.remaining;
            if (git->second.remaining == 0) {
                done_groups.push_back(gid);
                prefab_groups.erase(git);
            }
        }
        e.prefab_groups.clear();
    }

    [[nodiscard]] std::uint64_t db_generation() {
        const std::lock_guard lock(mutex);
        return generation;
    }

    // Its textures stay until the end of the upload step.
    void unbind_replaced(Entry& e) {
        if (!e.replace) return;
        { const std::lock_guard lock(mutex); e.replace = false; }
        renderer.release_replaced(e.id);
    }

    // Under the mutex: the entry of `id` as it is now, or nullptr.
    Entry* entry_of(std::uint64_t id) const {
        const auto it = entries.find(id);
        return it != entries.end() ? it->second.get() : nullptr;
    }

    // Under the mutex: a bound entry the renderer freed since; asks no renderer store.
    static bool released(const Entry& e) { return e.stage == Stage::Bound && e.freed; }

    // The renderer's release freed `ids`: a bound entry among them is marked; one in an earlier stage asks the renderer at its upload.
    void on_freed(std::span<const std::uint64_t> ids) {
        const std::lock_guard lock(mutex);
        for (const std::uint64_t id : ids)
            for (const std::uint64_t entry : {id, part_entry(id)})
                if (Entry* e = entry_of(entry); e != nullptr && e->stage == Stage::Bound && e->kind != Kind::Foreign) { e->freed = true; e->use.reset(); }
    }

    // Under the mutex: an asset a release changed is read again; what it had bound stays drawn until the new one binds.
    void renew(std::uint64_t id) {
        const auto it = entries.find(id);
        if (it == entries.end() || (it->second->refs == 0 && !it->second->scene_owned)) return;
        reread(it->second, true);
        ++c.renewed;
    }

    // Under the mutex, for an entry no thread reads or decodes: a fresh entry in its place, queued; `unbind` when the
    // renderer still holds what it bound, which the upload that binds it again replaces.
    void reread(std::unique_ptr<Entry>& slot, bool unbind) {
        const Entry& old = *slot;
        auto e = std::make_unique<Entry>();
        e->id = old.id;
        e->key = old.key;
        e->refs = old.refs;
        e->chunk_refs = old.chunk_refs;
        e->scene_owned = old.scene_owned;
        e->awaited = old.awaited;
        e->ahead_groups = old.ahead_groups;
        e->scene_loads = old.scene_loads;
        e->need_skin = old.need_skin || old.skin_wanted;
        e->skin_probe.store(old.skin_probe.load(std::memory_order_relaxed), std::memory_order_relaxed);
        e->asset = old.asset;
        e->pictures = static_cast<std::uint8_t>(old.pictures | old.more_pictures);
        e->replace = (unbind && bound_here(old)) || old.asset != 0;
        e->renewed = e->replace;
        if (e->replace && old.kind == Kind::Mesh && db)
            if (const auto model = db->find_subasset_owner(assets::AssetId{old.id}); model != nullptr) e->model = model->id.value;
        if (e->replace && old.kind != Kind::Mesh && !is_bound(old.stage)) e->model = old.model;
        e->use = old.use;
        if (old.stage == Stage::Bound && old.kind != Kind::Foreign) {
            c.resident_bytes -= old.ours ? old.bytes : 0;
            if (old.kind == Kind::Mesh) --c.meshes; else --c.materials;
        }
        const std::uint64_t id = old.id;
        slot = std::move(e);
        reads.push_back(id);
    }

    // Under the mutex: an entry one of whose textures left the store before it was bound is read next, its textures `for_itself`.
    void read_again(std::unique_ptr<Entry>& slot, bool for_itself) {
        std::vector<std::uint64_t> groups = std::move(slot->prefab_groups);
        const bool stale = slot->stale;
        const std::unique_ptr<PreparedExtraDoc> was = slot->holds_document ? std::move(slot->extra) : nullptr;
        if (slot->document != 0) {
            const std::uint64_t id = slot->id;
            slot = document_part(id, was->part, was->asked);
            reads.push_back(id);
        } else {
            reread(slot, true);
            if (was != nullptr) {
                slot->kind = Kind::ExtraDoc;
                slot->holds_document = true;
                slot->extra = std::make_unique<PreparedExtraDoc>();
                slot->extra->doc = was->doc;
            }
        }
        slot->prefab_groups = std::move(groups);
        slot->stale = stale;
        slot->alone = for_itself;
        reads.pop_back();
        reads.push_front(slot->id);
    }

    // The changed index in place of the old one: an entry of a changed asset, whose binding reads a changed file, that failed or misses a
    // file is read again; one read or decoded meanwhile is once it is bound.
    void take(std::shared_ptr<assets::Database> fresh, const Changes& changes) {
        if (ImpostorsBeside* maker = renderer.impostors_beside(); maker != nullptr) maker->source(fresh);
        {
            const std::lock_guard lock(mutex);
            if (db) retired.push_back(std::move(db));
            db = std::move(fresh);
            ++generation;
            for (const std::string& path : changes.paths) changed_paths[path] = generation;
            if (follows_scenes) scene_changes.add(changes);
            bool prefab_read = false;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> again;  // with the changed texture set a material reads
            const auto set_of = [&changes](const Entry& e) -> std::uint64_t {
                if (e.kind == Kind::Material || e.kind == Kind::GraphMaterial)
                    for (const auto& use : e.uses) if (const auto at = changes.sets.find(use.second); at != changes.sets.end()) return at->second;
                return 0;
            };
            for (const auto& [id, e] : entries) {
                if (e->stage == Stage::Queued) continue;
                if (e->holds_document) {
                    // what it binds is a scene's; read before the change, it is looked at once it is bound
                    e->stale = e->stale || (follows_scenes && !is_bound(e->stage));
                    prefab_read = prefab_read || e->stale;
                    continue;
                }
                // each changed or new record has a path, so none passes an entry that is read or decoded
                if (!is_bound(e->stage)) { e->stale = e->stale || !changes.paths.empty(); continue; }
                bool changed = std::binary_search(changes.ids.begin(), changes.ids.end(), e->asset != 0 ? e->asset : id) || (e->missed && changes.arrived) || (e->stage == Stage::Failed && !changes.ids.empty());
                for (std::size_t i = 0; !changed && i < e->uses.size(); ++i) {
                    const auto it = changed_paths.find(e->uses[i].second);
                    changed = it != changed_paths.end() && it->second == generation;
                }
                if (!changed) continue;
                if (e->kind != Kind::Environment) again.emplace_back(id, set_of(*e));
                else if (!e->freed) environment_changed.push_back(id);
            }
            if (prefab_read) prefab_changes.add(changes);
            for (const auto& [id, set] : again) {
                renew(id);
                with_set(id, set);
            }
        }
        renderer.take_new_index();
        wake.notify_all();
    }

    // The upload's and the reader's: the store holds texels of `key` from before the change of its file, and `e` brings the ones after it.
    [[nodiscard]] bool outdated(const Entry& e, const std::string& key, const std::string& path) {
        if (e.generation == 0 || path.empty()) return false;
        const std::lock_guard lock(mutex);
        const auto it = changed_paths.find(path);
        if (it == changed_paths.end() || e.generation < it->second) return false;
        const auto of = texels.find(key);
        return of == texels.end() || of->second.generation < it->second;
    }
    // Under the mutex: the streamer bound it, for a chunk or for a scene that waited for it.
    static bool bound_here(const Entry& e) { return e.replace || (e.stage == Stage::Bound && e.kind != Kind::Foreign && (e.ours || e.scene_owned)); }
    // The texture under `key` leaves its key to a new one; the materials bound to it read it until they are bound again.
    [[nodiscard]] std::vector<std::string> set_aside(const std::string& key) {
        Aside aside{key + "#aside" + std::to_string(++aside_serial), key, renderer.texture_readers(key)};
        // one that waits since an earlier change reads the texels of then
        for (const Aside& before : asides)
            if (before.of == key) std::erase_if(aside.readers, [&](std::uint64_t id) { return std::ranges::find(before.readers, id) != before.readers.end(); });
        asides.push_back(std::move(aside));
        return renderer.textures().set_aside(key, asides.back().key);
    }
    // A picture without texels: the material is read again when files come, and what the store holds of a file that is gone goes.
    void without_texels(Entry& e, const Texture& t) {
        e.missed = true;
        std::string key;
        const bool held = find_material_texture(renderer.textures(), t.key, t.spec.min_channels, key) != 0;
        const auto known = texels.find(key);
        const std::string path = t.path.empty() && known != texels.end() ? known->second.path : t.path;
        e.uses.emplace_back(held ? key : t.key, path);
        if (held && t.gone && outdated(e, key, path)) texture_gone(e, key, path);
    }
    void texture_gone(const Entry& e, const std::string& key, const std::string& path) {
        std::vector<std::string> aliases = set_aside(key);
        renderer.texture_replaced(key);
        for (const std::string& alias : aliases) renderer.texture_replaced(alias);
        const std::lock_guard lock(mutex);
        texels[key] = {e.generation, path, std::move(aliases)};
    }
    // A lamp's table leaves its key first where its file changed: `bind` keeps what the key holds.
    void replace_lamp_texture(const Entry& e, const std::string& key, const std::string& path, const std::function<void()>& bind) {
        const bool held = renderer.textures().find(key) != 0, replaced = held && outdated(e, key, path);
        const std::vector<std::string> aliases = replaced ? set_aside(key) : std::vector<std::string>{};
        bind();
        if (!held || replaced) texture_added(e, key, path, replaced, aliases);
    }
    void texture_added(const Entry& e, const std::string& key, const std::string& path, bool replaced, std::vector<std::string> aliases) {
        {
            const std::lock_guard lock(mutex);
            Texels& now = texels[key];
            if (e.generation != 0) now.generation = e.generation;
            now.path = path;
            aliases.insert(aliases.end(), std::make_move_iterator(now.aliases.begin()), std::make_move_iterator(now.aliases.end()));
            now.aliases.clear();
        }
        if (!replaced && aliases.empty()) return;
        for (const std::string& alias : aliases) {
            (void)renderer.textures().add_alias(alias, key);
            // it kept the sampler of the texture before
            if (renderer.textures().has_sampler_settings(key)) renderer.textures().set_sampler_settings(alias, renderer.textures().sampler_settings(key));
        }
        renderer.texture_replaced(key);
        for (const std::string& alias : aliases) renderer.texture_replaced(alias);
    }

    // Under the mutex, the upload's: a changed profile or picture is read again. A profile somebody binds before it is in is as new.
    void renew_environment(std::uint64_t id) {
        renew(id);
        if (Entry* e = entry_of(id); e != nullptr) e->profile_at = renderer.volumes().given_serial();
    }

    // Under the mutex: an entry that replaces what the scenes bound under `id`.
    std::unique_ptr<Entry>& add_replacing(std::uint64_t id, std::uint64_t name) {
        std::unique_ptr<Entry>& slot = entries[id];
        slot = std::make_unique<Entry>();
        slot->id = id;
        slot->key = hex16(name);
        slot->scene_owned = slot->replace = slot->renewed = true;
        reads.push_back(id);
        ++c.requested;
        return slot;
    }

    // Under the mutex: what a scene bound of a changed asset is replaced from here; `take` has queued what was bound here.
    void adopt_bound(std::uint64_t id) {
        const auto it = entries.find(id);
        if (it == entries.end()) { add_replacing(id, id)->profile_at = renderer.volumes().given_serial(); return; }
        Entry& e = *it->second;
        if (bound_here(e)) return;
        e.scene_owned = true;
        if (e.stage == Stage::Queued) { e.replace = e.renewed = true; return; }
        if (!is_bound(e.stage)) { e.stale = true; return; }
        reread(it->second, true);
        it->second->replace = it->second->renewed = true;
        ++c.renewed;
    }

    // Under the mutex: what is read again because of the changed texture set `set` goes in with the rest of it.
    void with_set(std::uint64_t id, std::uint64_t set) {
        if (Entry* e = entry_of(id); set != 0 && e != nullptr && e->replace && e->model == 0 && !is_bound(e->stage)) e->model = set;
    }

    // Under the mutex: one entry reads a page for every sprite of it.
    void adopt_page(std::uint64_t page) {
        const std::vector<std::uint64_t> members = renderer.sprite_page_members(page);
        for (const std::uint64_t id : members)
            if (const Entry* e = entry_of(id); e != nullptr && bound_here(*e)) { if (is_bound(e->stage)) renew(id); return; }
        adopt_bound(members.empty() ? page : members.front());
    }

    bool in_chunk(std::uint64_t id) const {
        const Entry* e = entry_of(id);
        return e != nullptr && e->chunk_refs != 0;
    }

    // Under the mutex: one reference for all the chunks that name the picture, independent of the file's own entry.
    void want_parts(const Renderer::BoundAsset& b, bool changed) {
        const bool picture = (b.parts & Renderer::kTexturePart) == 0;
        const bool streamed = picture && in_chunk(b.id);
        if (picture && !streamed && departed.contains(b.id) && !changed) return;
        const std::uint64_t id = part_entry(b.id);
        const auto it = entries.find(id);
        if (it == entries.end()) {
            Entry& e = *add_replacing(id, b.id);
            e.asset = b.id;
            e.pictures = b.parts;
            if (streamed) { e.scene_owned = false; e.refs = 1; }
            return;
        }
        Entry& e = *it->second;
        if (streamed && released(e)) e.scene_owned = false;
        if (streamed && !e.scene_owned) e.refs = 1;
        if (e.stage == Stage::Queued) { e.pictures |= b.parts; return; }
        if (!changed && !e.freed && (b.parts & ~(e.pictures | e.more_pictures)) == 0) return;
        e.more_pictures |= b.parts;
        if (is_bound(e.stage)) reread(it->second, true);
        else e.stale = true;
    }

    // The upload's, before it binds: entries for what the scenes bound of the changed files, and for the pictures of probes and lamps
    // the frames drew without, which stand in a chunk.
    void adopt() {
        Changes changes;
        {
            const std::lock_guard lock(mutex);
            std::swap(changes, scene_changes);
            adopting = !changes.ids.empty() || !changes.names.empty();
            for (const std::uint64_t id : std::exchange(environment_changed, {})) renew_environment(id);
        }
        const std::vector<Renderer::BoundAsset> bound = adopting ? renderer.bound_assets(changes.ids, changes.names) : std::vector<Renderer::BoundAsset>{};
        const std::lock_guard lock(mutex);
        const auto missing = renderer.take_missing_parts([this](std::uint64_t id) { return in_chunk(id) || departed.contains(id); });
        adopting = false;
        std::set<std::uint64_t> pages;
        for (const Renderer::BoundAsset& b : bound) {
            const SpriteBinding* const sprite = renderer.sprite_binding(b.id);
            if (sprite != nullptr || renderer.sprite_page_block(b.id) != 0) {
                if (follows_pages) pages.insert(sprite != nullptr ? sprite->page : b.id);
            } else if (b.parts == 0) {
                adopt_bound(b.id);
                with_set(b.id, b.set);
            }
            if (b.parts != 0) want_parts(b, true);
        }
        for (const std::uint64_t page : pages) adopt_page(page);
        for (const Renderer::BoundAsset& b : missing) want_parts(b, false);
        departed.clear();
        if (!reads.empty()) wake.notify_one();
    }

    void drop_asides() {
        if (asides.empty()) return;
        {
            const std::lock_guard lock(mutex);
            const auto bound_again = [this](std::uint64_t id) {
                const Entry* e = entry_of(id);
                return e != nullptr ? !e->replace : std::ranges::find(replaced_unwanted, id) == replaced_unwanted.end();
            };
            for (Aside& a : asides) std::erase_if(a.readers, bound_again);
        }
        std::erase_if(asides, [this](const Aside& a) { return a.readers.empty() && (renderer.textures().remove(a.key), true); });
    }

    // The textures of what waits to be bound, for a sweep on the owner's thread.
    void hold_waiting(std::vector<std::string>& keys) {
        const std::lock_guard lock(mutex);
        for (const Entry* e : uploads) {
            if (!e->loaded()) continue;
            if (e->asset != 0 && (e->pictures & Renderer::kTexturePart) == 0) continue;  // probes and lamps read their own files
            for (const auto& [key, path] : e->uses) keys.push_back(key);
            for (const Texture& t : e->textures) if (const std::string& key = t.read != nullptr ? t.read->store_key : t.store_key; !key.empty()) keys.push_back(key);
            keys.insert(keys.end(), e->touched.added.begin(), e->touched.added.end());
        }
    }

    // An index of the owner's thread, opened on whatever thread asks.
    void open_callers(std::unique_ptr<assets::Database>& out, std::shared_ptr<const GraphGuidMap>& guids) const {
        out = std::make_unique<assets::Database>(project->resolved_root());
        (void)out->open();
        guids = std::make_shared<const GraphGuidMap>(graph_guid_map(out->manifest(), out->assets_dir()));
    }
    // Under the mutex, the owner's thread: what the first opening brought for it.
    void take_opened() {
        hurry_db = std::move(arrived.callers);
        hurry_guids = std::move(arrived.guids);
        hurry_generation = generation;
        beside = Beside::None;
    }
    // The owner's thread, before it reads the project or an index: waits for the first opening. False: it failed.
    [[nodiscard]] bool first_opening() {
        std::unique_lock lock(mutex);
        if (beside == Beside::Open) {
            const core::LoadWait held("the asset index a question of a script needs");
            moved.wait(lock, [&] { return beside != Beside::Open; });
        }
        if (beside == Beside::Opened) take_opened();
        return beside != Beside::OpenFailed;
    }
    // The owner's thread: the database a hurry reads, opened beside the frame wherever the index came that way.
    void open_hurry() {
        const std::uint64_t now = db_generation();
        if (hurry_db && hurry_generation == now) return;
        hurry_generation = now;
        if (next_hurry_db && next_hurry_generation == now) { hurry_db = std::move(next_hurry_db); hurry_guids = std::move(next_hurry_guids); }
        else open_callers(hurry_db, hurry_guids);
    }

    void bound(Entry& e) {
        e.stage = Stage::Bound;
        if (e.ours) e.use = loaders.claims().use(e.id, e.claim != nullptr);
        e.claim.reset();
        e.refining = e.levels_later && e.head.reverse;
        if (renderer.coarse_loading() && !e.uses.empty()) {
            e.on_detail_change.reset();
            check_textures(e);
            if (e.textures_pending) head_materials.insert(e.id);
        }
        e.freed = false;
        if (e.renewed) ++c.replaced;
        ++c.bound;
        published_bound.store(c.bound, std::memory_order_relaxed);
        c.resident_bytes += e.ours ? e.bytes : 0;
        c.resident_peak = std::max(c.resident_peak, c.resident_bytes);
        if (e.kind == Kind::Mesh) ++c.meshes; else ++c.materials;
        if (e.refs == 0 && e.ours && !e.scene_owned) drop_bound(e);
    }

    void drop_bound(const Entry& e) {
        if (e.kind == Kind::Environment) picture_drops.push_back(e.id);
        else unwanted.push_back(e.id);
    }

    // The upload's remaining time, with one release even on a full frame so a steady arrival cannot starve the queue.
    void free_pictures() {
        JAGE_PROFILE_ZONE("stream.assets.release-pictures", "renderer");
        do {
            std::uint64_t asset = 0;
            {
                const std::lock_guard lock(mutex);
                if (picture_drops.empty()) return;
                const auto it = entries.find(picture_drops.front());
                picture_drops.pop_front();
                if (it == entries.end() || it->second->scene_owned) continue;
                Entry& e = *it->second;
                asset = e.asset != 0 ? e.asset : e.id;
                if (e.asset != 0 ? in_chunk(asset) : e.refs != 0) continue;
                e.refs = 0;
                e.use.reset();
                const bool shared = loaders.claims().used(e.id);
                if (is_bound(e.stage)) {
                    if (e.stage == Stage::Bound) {
                        if (e.ours) c.resident_bytes -= e.bytes;
                        --c.materials;
                        ++c.released;
                    }
                    entries.erase(it);
                }
                if (shared) continue;
            }
            renderer.release_streamed_picture(asset);
        } while (platform::monotonic_ns() < until);
    }

    // Under the mutex: an entry no chunk asks for any more; what it came to replace is released with the next upload.
    void forget(std::unordered_map<std::uint64_t, std::unique_ptr<Entry>>::iterator it) {
        if (it->second->replace && it->second->asset == 0) replaced_unwanted.push_back(it->first);
        if (!it->second->ahead.empty()) ahead_unwanted.push_back(it->second->ahead);
        entries.erase(it);
    }

    // What nothing names any more leaves with the step's time, one part at least; its textures go with the step's one sweep.
    void free_unwanted() {
        std::vector<std::string> waited;
        bool more = false;
        {
            const std::lock_guard lock(mutex);
            for (std::string& key : ahead_unwanted)
                if (std::ranges::none_of(entries, [&](const auto& e) { return e.second->ahead == key; })) waited.push_back(std::move(key));
            ahead_unwanted.clear();
            for (const std::uint64_t id : replaced_unwanted) {
                if (Entry* e = entry_of(id); e == nullptr) releasing.push_back(id);
                else if (e->stage != Stage::Bound) e->replace = true;  // asked for again
            }
            replaced_unwanted.clear();
            more = take_unwanted();
        }
        for (const std::string& key : waited) drop_ahead(key);
        for (;;) {
            if (!releasing.empty()) (void)renderer.release_streamed_assets(releasing, false);
            const std::lock_guard lock(mutex);
            releasing.clear();
            if (!more || platform::monotonic_ns() >= until) return;
            more = take_unwanted();
        }
    }
    // Under the mutex: the next of them go to `releasing`; true when more are left.
    bool take_unwanted() {
        const auto end = unwanted.begin() + static_cast<std::ptrdiff_t>(std::min(unwanted.size(), kReleasePart));
        for (auto id = unwanted.begin(); id != end; ++id) {
            const auto it = entries.find(*id);
            if (it == entries.end() || it->second->refs != 0 || it->second->stage != Stage::Bound || it->second->scene_owned) continue;
            releasing.push_back(*id);
            c.resident_bytes -= it->second->bytes;
            if (it->second->kind == Kind::Mesh) --c.meshes; else --c.materials;
            entries.erase(it);
        }
        unwanted.erase(unwanted.begin(), end);
        std::erase_if(releasing, [this](std::uint64_t id) { return loaders.claims().used(id); });
        c.released += releasing.size();
        return !unwanted.empty();
    }
};

StreamedAssets::StreamedAssets(Renderer& renderer, scene::Project& project) : impl_(std::make_unique<Impl>(renderer, project)) {}
StreamedAssets::~StreamedAssets() = default;

bool StreamedAssets::open_databases(const scene::Project& project, Databases& out, std::string& error) {
    out.project = std::make_unique<scene::Project>();
    // a project opened from no folder has no assets: the streamer then answers for run-time ids alone
    if (project.resolved_root() != nullptr && !out.project->open(std::string(project.folder()), error)) return false;
    out.reader = std::make_shared<assets::Database>(project.resolved_root());
    if (!out.reader->open()) { error = "the asset database of " + std::string(project.folder()) + " did not open"; return false; }
    out.callers = std::make_unique<assets::Database>(project.resolved_root());
    (void)out.callers->open();
    out.guids = std::make_shared<const GraphGuidMap>(graph_guid_map(out.callers->manifest(), out.callers->assets_dir()));
    return true;
}

bool StreamedAssets::start(std::string& error) {
    Databases opened;
    return open_databases(impl_->given, opened, error) && start(std::move(opened), error);
}

bool StreamedAssets::start(Databases&& databases, std::string& error) {
    Impl& m = *impl_;
    m.folder = std::string(m.given.folder());
    m.project = std::move(databases.project);
    m.db = std::move(databases.reader);
    if (ImpostorsBeside* beside = m.renderer.impostors_beside(); beside != nullptr) beside->source(m.db);
    m.hurry_db = std::move(databases.callers);
    m.hurry_guids = std::move(databases.guids);
    m.hurry_generation = m.db_generation();
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Impl::reader_main, &m, m.thread)) { error = "the thread jage-stream-assets did not start"; return false; }
    return true;
}

bool StreamedAssets::start_beside(std::string& error) {
    Impl& m = *impl_;
    m.folder = std::string(m.given.folder());
    m.beside = Impl::Beside::Open;
    if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Impl::reader_main, &m, m.thread)) return true;
    error = "the thread jage-stream-assets did not start";
    return false;
}

void StreamedAssets::refresh_beside() {
    Impl& m = *impl_;
    std::string error;
    (void)poll(error);  // one that has arrived was read from already
    std::unique_lock lock(m.mutex);
    while (m.beside == Impl::Beside::Refreshed) {  // it arrived since
        lock.unlock();
        (void)poll(error);
        lock.lock();
    }
    // still opening: the index it reads may be the old one, so it opens again before that opening counts
    if (m.beside == Impl::Beside::Open) { m.reopen = true; return; }
    if (m.beside == Impl::Beside::OpenFailed) return;
    if (m.beside == Impl::Beside::Opened) m.arrived = {};
    m.beside = Impl::Beside::Refresh;
    m.wake.notify_all();
}

bool StreamedAssets::index_under_way() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->beside == Impl::Beside::Refresh || impl_->beside == Impl::Beside::Refreshing || impl_->beside == Impl::Beside::Refreshed || impl_->beside == Impl::Beside::RefreshFailed;
}

bool StreamedAssets::poll(std::string& error) {
    Impl& m = *impl_;
    std::shared_ptr<assets::Database> fresh;
    std::unique_ptr<assets::Database> callers;
    std::shared_ptr<const GraphGuidMap> guids;
    Changes changes;
    bool again = false;
    {
        const std::lock_guard lock(m.mutex);
        switch (m.beside) {
            case Impl::Beside::Opened: m.take_opened(); return true;
            case Impl::Beside::Refreshed:
                fresh = std::move(m.arrived_index);
                changes = std::move(m.arrived_changes);
                callers = std::move(m.arrived.callers);
                guids = std::move(m.arrived.guids);
                break;
            case Impl::Beside::RefreshFailed:
                core::emit(core::Severity::Warning, "renderer", "the asset database of " + m.folder + " did not open again: the assets stay as they were");
                break;
            case Impl::Beside::OpenFailed: error = m.beside_error; return false;
            case Impl::Beside::None:
            case Impl::Beside::Open:
            case Impl::Beside::Refresh:
            case Impl::Beside::Refreshing: return true;
        }
        m.beside = Impl::Beside::None;
        again = std::exchange(m.refresh_again, false);
    }
    if (fresh == nullptr) return true;
    m.take(std::move(fresh), changes);
    if (again) {
        const std::lock_guard lock(m.mutex);
        m.beside = Impl::Beside::Refresh;
        m.wake.notify_all();
    }
    m.next_hurry_db = std::move(callers);
    m.next_hurry_guids = std::move(guids);
    m.next_hurry_generation = m.db_generation();
    return true;
}

assets::DerivationCache* StreamedAssets::derivations() noexcept {
    return impl_ && impl_->hurry_db ? &impl_->hurry_db->derivations() : nullptr;
}

const scene::Project* StreamedAssets::project() const noexcept {
    const std::lock_guard lock(impl_->mutex);
    return impl_->project.get();
}

void StreamedAssets::set_world_materials(const streaming::WorldIndex& index) {
    std::unordered_set<std::uint64_t> ids;
    for (const streaming::MaterialUse& use : index.materials()) ids.insert(use.material_id);
    const std::lock_guard lock(impl_->mutex);
    impl_->world_materials.swap(ids);
}

void StreamedAssets::set_texture_profile(std::string profile) {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    m.texture_profile = std::move(profile);
}

void StreamedAssets::set_impostor_grid(const RenderSettings& settings) noexcept {
    impl_->impostor_frames.store(settings.impostor_frames, std::memory_order_relaxed);
    impl_->impostor_frame_size.store(settings.impostor_frame_size, std::memory_order_relaxed);
}

bool StreamedAssets::refresh(std::string& error) {
    Impl& m = *impl_;
    if (!m.first_opening()) { error = m.beside_error; return false; }
    auto fresh = std::make_shared<assets::Database>(m.project->resolved_root());
    if (!fresh->open()) { error = "the asset database of " + std::string(m.project->folder()) + " did not open again"; return false; }
    return refresh(std::move(fresh), error);
}

bool StreamedAssets::refresh(std::shared_ptr<assets::Database> fresh, std::string& error) {
    JAGE_PROFILE_ZONE("stream.assets.refresh", "renderer");
    Impl& m = *impl_;
    if (!m.first_opening()) { error = m.beside_error; return false; }
    if (!fresh || fresh->root() != m.project->folder()) { error = "no prepared asset database for this project"; return false; }
    std::shared_ptr<assets::Database> old;
    {
        const std::lock_guard lock(m.mutex);
        old = m.db;
    }
    const Changes changes = changes_between(old.get(), *fresh);
    old.reset();
    m.take(std::move(fresh), changes);
    return true;
}

std::vector<Renderer::StoreName> texture_store_names(const assets::Manifest& manifest, std::span<const std::string> paths) {
    std::vector<Renderer::StoreName> out;
    for (const std::string& path : paths) {
        const assets::ManifestEntry* const entry = manifest.find_path(path);
        const std::uint64_t id = entry != nullptr ? entry->id.value : 0;
        out.push_back({path, id});
        if (entry == nullptr) continue;
        out.push_back({hex16(id), id});
        if (!entry->legacy_id.empty()) out.push_back({"guid:" + entry->legacy_id, id});
        // a material may name a picture by a part of it, or by a former id
        for (const assets::SubAsset& part : entry->subassets) out.push_back({hex16(part.id.value), id});
        for (const assets::SubAssetAlias& alias : entry->aliases) out.push_back({hex16(alias.id.value), id});
    }
    std::ranges::sort(out, {}, &Renderer::StoreName::key);
    return out;
}

bool StreamedAssets::replaces(std::span<const std::uint64_t> ids, std::span<const Renderer::StoreName> names) const {
    {
        // a document's cloth and shapes are made of their mesh and no upload replaces them, as a camera target's file
        const std::lock_guard lock(impl_->mutex);
        for (const auto& [item, from] : impl_->held_items)
            if ((item.first == HeldKind::Cloth || item.first == HeldKind::Shape || item.first == HeldKind::Target) &&
                std::ranges::any_of(ids, [&](std::uint64_t id) { return item.second == id || from.how.contains("\n" + hex16(id) + "\n"); })) return false;
    }
    return !impl_->renderer.bound_for_caller(ids, names);
}

void StreamedAssets::set_follows_scenes(bool on, bool sprite_pages) {
    const std::lock_guard lock(impl_->mutex);
    impl_->follows_scenes = on;
    impl_->follows_pages = sprite_pages;
}

void StreamedAssets::watch_project() {
    const std::lock_guard lock(impl_->mutex);
    impl_->watches = true;
    impl_->wake.notify_all();
}

void StreamedAssets::set_model_reader(ModelReader reader) { impl_->model_reader = std::move(reader); }

void StreamedAssets::publish_models() {
    Impl& m = *impl_;
    std::vector<std::function<void()>> ready;
    {
        const std::lock_guard lock(m.mutex);
        const std::vector<std::uint64_t> open = m.models_open(false);
        for (Entry* e : m.uploads) {
            if (!e->publish || !e->loaded() || (e->refs == 0 && !e->scene_owned) || Impl::held_back(*e)) continue;
            if (!Impl::copies_ended(*e) || Impl::copies_failed(*e) || std::ranges::find(open, e->model) != open.end()) continue;
            ready.push_back(std::exchange(e->publish, nullptr));
            e->published = true;
        }
    }
    for (const std::function<void()>& publish : ready) publish();
}

void StreamedAssets::register_graph_schemas() {
    Impl& m = *impl_;
    std::vector<std::pair<std::shared_ptr<const GraphMaterialSource>, std::string>> list;
    {
        const std::lock_guard lock(m.mutex);
        list.swap(m.graph_schemas);
    }
    for (const auto& [source, reference] : list) (void)shadergraph::register_material_schema(source->graph, reference);
}

// Reads no renderer store: it runs beside the render thread's upload.
void StreamedAssets::want(std::uint32_t chunk, std::span<const std::uint64_t> ids) {
    want(chunk, ids, {});
}

void StreamedAssets::want(std::uint32_t chunk, std::span<const std::uint64_t> ids, std::shared_ptr<const LoadGroups> groups) {
    Impl& m = *impl_;
    register_graph_schemas();
    {
        const std::lock_guard lock(m.mutex);
        if (ids.empty() || m.chunks.contains(chunk) || m.planning.contains(chunk)) return;
        HeadRequest request{{ids.begin(), ids.end()}, std::move(groups)};
        if (request.groups && m.renderer.coarse_loading()) {
            auto job = std::make_shared<Impl::ChunkPlan>(Impl::ChunkPlan{chunk, std::move(request)});
            m.planning.emplace(chunk, job);
            m.plans.push_back(std::move(job));
        } else m.admit(chunk, std::move(request), {});
    }
    m.wake.notify_one();
}

bool StreamedAssets::ready(std::uint32_t chunk) const { return ready(chunk, impl_->detail()); }

bool StreamedAssets::ready(std::uint32_t chunk, LoadDetail detail) const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.chunks.find(chunk);
    if (m.planning.contains(chunk)) return false;
    return it == m.chunks.end() || m.complete(it->second, detail, m.chunk_sets.at(chunk));
}

bool StreamedAssets::ready(std::span<const std::uint64_t> ids, LoadDetail detail) const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    return m.complete(ids, detail, {});
}

LoadWaiter StreamedAssets::wait(std::uint32_t chunk, LoadDetail detail) const {
    return {[this, owner = std::weak_ptr(impl_->lifetime), chunk, detail] { return owner.expired() || ready(chunk, detail); }};
}

LoadWaiter StreamedAssets::wait(std::span<const std::uint64_t> ids, LoadDetail detail) const {
    return {[this, owner = std::weak_ptr(impl_->lifetime), list = std::vector<std::uint64_t>(ids.begin(), ids.end()), detail] {
        return owner.expired() || ready(list, detail);
    }};
}

void StreamedAssets::set_place_query(PlaceQuery query) { impl_->place_query = std::move(query); }

bool StreamedAssets::ready(Place place, LoadDetail detail) const {
    return impl_->place_query && impl_->place_query(place, detail);
}

LoadWaiter StreamedAssets::wait(Place place, LoadDetail detail) const {
    return {[this, owner = std::weak_ptr(impl_->lifetime), place, detail] { return owner.expired() || ready(place, detail); }};
}

void StreamedAssets::release(std::uint32_t chunk) {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.chunks.find(chunk);
    if (m.planning.erase(chunk)) m.moved.notify_all();
    if (it == m.chunks.end()) return;
    for (const std::uint64_t id : it->second) {
        const auto e = m.entries.find(id);
        if (e == m.entries.end() || e->second->chunk_refs == 0) continue;
        Entry& x = *e->second;
        if (--x.chunk_refs == 0) {
            if (x.stage != Stage::Bound || x.kind == Kind::Foreign || x.kind == Kind::Sprite) m.departed.insert(id);
            if (const Entry* part = m.entry_of(part_entry(id)); part != nullptr && !part->scene_owned) m.picture_drops.push_back(part->id);
        }
        if (--x.refs != 0) continue;
        if (x.stage == Stage::Bound && x.ours && !x.scene_owned) m.drop_bound(x);
        else if ((x.stage == Stage::Bound || x.stage == Stage::Failed) && !x.scene_owned) m.forget(e);
    }
    m.chunks.erase(it);
    m.chunk_sets.erase(chunk);
}

void StreamedAssets::close() { impl_->close(); }

bool StreamedAssets::closed() const { return impl_->closed(); }

std::shared_ptr<const void> StreamedAssets::take_databases() {
    Impl& m = *impl_;
    struct Left {
        std::unique_ptr<scene::Project> project;
        Databases arrived;
        std::shared_ptr<const GraphGuidMap> guids;
        std::vector<std::shared_ptr<assets::Database>> readers;
        std::unique_ptr<assets::Database> callers;
        assets::KeptModels::Models models;
    };
    const auto left = std::make_shared<Left>();
    if (!m.stopping.load() || !m.closed()) return left;
    left->models = m.kept_models.take_all();
    left->project = std::move(m.project);
    left->arrived = std::move(m.arrived);
    left->guids = std::move(m.hurry_guids);
    left->readers = std::move(m.retired);
    left->readers.push_back(std::move(m.db));
    left->readers.push_back(std::move(m.arrived_index));
    left->callers = std::move(m.hurry_db);
    return left;
}

void StreamedAssets::prefer(std::uint32_t chunk) {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.chunks.find(chunk);
    if (it == m.chunks.end()) return;
    for (auto r = it->second.rbegin(); r != it->second.rend(); ++r) {
        const auto q = std::find(m.reads.begin(), m.reads.end(), *r);
        if (q == m.reads.end()) continue;
        m.reads.erase(q);
        m.reads.push_front(*r);
    }
    // a document's first part stays ahead of them: materials that fill the cap wait for it
    if (m.first_parts != 0) std::stable_partition(m.reads.begin(), m.reads.end(), [&m](std::uint64_t id) { return m.first_part(id); });
}

void StreamedAssets::finish(std::uint32_t chunk) {
    JAGE_PROFILE_ZONE("stream.assets.finish", "renderer");
    const core::LoadWait load_wait("a streamed chunk's assets");
    Impl& m = *impl_;
    if (!m.opened()) return;
    {
        std::unique_lock lock(m.mutex);
        m.moved.wait(lock, [&] { return m.stop || !m.planning.contains(chunk); });
        const auto it = m.chunks.find(chunk);
        if (it == m.chunks.end()) return;
        const std::vector<std::uint64_t> ids = it->second;
        for (auto r = ids.rbegin(); r != ids.rend(); ++r) {
            if (const auto e = m.entries.find(*r); e == m.entries.end() || e->second->stage != Stage::Queued) continue;
            if (const auto q = std::find(m.reads.begin(), m.reads.end(), *r); q != m.reads.end()) m.reads.erase(q);
            m.reads.push_front(*r);
        }
        ++m.hurrying;
        m.hurried_now.store(true, std::memory_order_relaxed);
        for (const Entry* e : m.uploads) m.hurry_parts(*e);
        const LoaderThreads::Hurry loaders_hurry(m.loaders);
        for (std::size_t i = 0; i < m.readers; ++i) m.loaders.first(&m.readers);
        m.wake.notify_one();
        for (;;) {
            bool pending = false;
            for (const std::uint64_t id : ids) {
                if (const Entry* e = m.entry_of(id); e && !is_bound(e->stage)) { pending = true; break; }
            }
            if (!pending || m.stop) break;
            if (m.uploads.empty()) {
                m.moved.wait(lock);
                continue;
            }
            Entry* ready = nullptr;
            const auto select_ready = [&] {
                for (Entry* e : m.uploads) {
                    if (e->decoded.load(std::memory_order_acquire)) { ready = e; return true; }
                }
                return false;
            };
            // Let small jobs release slots ahead of a long decode. Help the pool if it cannot progress.
            if (jobs::worker_count() > 1) m.moved.wait_for(lock, std::chrono::milliseconds(2), select_ready);
            else (void)select_ready();
            if (!ready) ready = m.uploads.front();
            lock.unlock();
            m.wait_loaded(*ready);
            (void)m.upload_batch(true);
            lock.lock();
        }
        ++m.c.hurried;
        if (--m.hurrying == 0) m.hurried_now.store(false, std::memory_order_relaxed);
    }
    m.wake.notify_one();
}

std::shared_ptr<const StreamedAssets::ScenePlan> StreamedAssets::prepare_scene(const scene::Project& project, const scene::Document& expanded) {
    JAGE_PROFILE_ZONE("stream.scene.plan", "renderer");
    auto plan = std::make_shared<ScenePlan>();
    scene_draws(expanded, plan->ids, plan->skins);
    plan->groups = std::make_shared<LoadGroups>(load_groups(expanded));
    plan->set = std::make_shared<LoadSet>(plan->groups->plan());
    plan->set->order(plan->ids);
    auto extra = extra_document(expanded, true, true);
    if (!extra->all().empty()) plan->extra = std::move(extra);
    plan->name = expanded.name();
    std::string folder, index, error;
    if (!expanded.name().empty()) {
        if (!hlod_folder(project, expanded.name(), folder, error) || !platform::checked_child(project.resolved_root().get(), folder, "index.json", index, error))
            core::emit(core::Severity::Warning, "renderer", error);
        else plan->far_field = platform::exists(index);
        if (plan->far_field && !plan->extra) plan->extra = std::move(extra);
    }
    return plan;
}

bool StreamedAssets::ready(const std::shared_ptr<SceneBind>& bind, LoadDetail detail) const {
    if (!bind || bind->owner.lock() != impl_->lifetime) return false;
    const auto& m = *impl_;
    const std::lock_guard lock(m.mutex);
    if (detail == LoadDetail::Whole && bind->pending.load(std::memory_order_acquire)) return false;
    return !bind->document_pending && m.complete(bind->ids, detail, *bind->set);
}

LoadWaiter StreamedAssets::wait(const std::shared_ptr<SceneBind>& bind, LoadDetail detail) const {
    return {[this, owner = std::weak_ptr(impl_->lifetime), bind, detail] { return owner.expired() || ready(bind, detail); }};
}

bool StreamedAssets::scene_pending(const std::shared_ptr<SceneBind>& bind) const {
    return bind && bind->owner.lock() == impl_->lifetime && !ready(bind, impl_->detail());
}

bool StreamedAssets::poll_scene(const ScenePlan& plan, std::shared_ptr<SceneBind>& bind, const RenderSettings& settings, std::string& error) {
    JAGE_PROFILE_ZONE("stream.scene.poll", "renderer");
    Impl& m = *impl_;
    const std::string_view name = plan.name;
    if (!bind || bind->owner.lock() != m.lifetime) {
        bind = std::make_shared<SceneBind>();
        bind->owner = m.lifetime;
        bind->groups = plan.groups;
        bind->set = plan.set ? plan.set : std::make_shared<LoadSet>();
        if (m.renderer.coarse_loading()) {
            const std::lock_guard lock(m.mutex);
            m.scene_sets.push_back(bind);
        }
        if (plan.extra) {
            AwaitedDocument asked;
            asked.scene = std::string(name);
            asked.document = plan.extra;
            asked.far_field = plan.far_field;
            asked.settings = std::make_shared<const RenderSettings>(settings);
            asked.profiles = m.renderer.volumes().given_serial();
            asked.asker = m.renderer.document_asker();
            for (const auto& sink : document_sinks_beside())
                if (auto word = sink.expect ? sink.expect(*asked.document, asked.asker) : nullptr) asked.expected.push_back(std::move(word));
            queue_document(std::move(asked), bind);
        }
        if (!plan.ids.empty()) queue_ahead(0, plan.ids, bind, plan.skins);
    }
    if (scene_pending(bind)) return false;
    if (!bind->took_end) {
        bind->took_end = true;
        if (!bind->draws.empty()) queue_ahead(0, bind->draws, bind, bind->skins);
        m.renderer.note_document_assets(name, std::move(bind->end.named));
        if (scene_pending(bind)) return false;
    }
    if (const auto id = bind->missing.load(std::memory_order_relaxed)) error = "could not bind scene asset " + hex16(id);
    else if (bind->end.lacking) error = "a scene component could not bind its assets";
    return true;
}

bool StreamedAssets::want_prefab_document(std::uint64_t group_id, std::string_view name, const scene::Document& expanded) {
    JAGE_PROFILE_ZONE("stream.prefab.want", "renderer");
    Impl& m = *impl_;
    register_graph_schemas();
    std::vector<std::pair<std::uint64_t, bool>> meshes;  // (id, need_skin)
    std::vector<std::uint64_t> materials;
    std::unordered_set<std::uint64_t> seen_mesh, seen_mat;
    bool has_extra = false;
    auto add_mesh = [&](const std::string& key, bool skinned) {
        if (key.empty()) return;
        const std::uint64_t mid = std::strtoull(key.c_str(), nullptr, 16);
        if (mid == 0 || core::is_script_local_id(mid)) return;
        const bool need_skin = skinned && !m.renderer.has_skin(mid);
        if (m.renderer.mesh_parts_bound(mid) && !need_skin) {
            std::vector<std::string> part_keys;
            for (std::uint32_t p = 0; p < m.renderer.mesh_part_count(mid); ++p) part_keys.push_back(p == 0 ? key : key + "#" + std::to_string(p));
            m.renderer.own_asset(mid, Renderer::AssetOwner::Scenes, std::move(part_keys));
            return;
        }
        if (seen_mesh.insert(mid).second) {
            meshes.emplace_back(mid, need_skin);
        } else if (need_skin) {
            for (auto& [id, sk] : meshes) if (id == mid) sk = true;
        }
    };
    auto add_mat = [&](const std::string& key) {
        if (key.empty()) return;
        const std::uint64_t matid = std::strtoull(key.c_str(), nullptr, 16);
        if (matid == 0 || core::is_script_local_id(matid)) return;
        if (m.renderer.skybox_bound(matid) || m.renderer.materials().find(key) != 0xFFFFFFFFu || m.renderer.decal_materials().find(key) != 0xFFFFFFFFu) {
            m.renderer.own_asset(matid, Renderer::AssetOwner::Scenes, {key});
            return;
        }
        if (seen_mat.insert(matid).second) materials.push_back(matid);
    };
    has_extra = collect_draws(expanded, add_mesh, add_mat, false);
    if (meshes.empty() && materials.empty() && !has_extra) return false;
    const std::map<std::string, int, std::less<>> gkw = m.renderer.materials().global_keywords();
    bool queued_any = false;
    {
        const std::lock_guard lock(m.mutex);
        m.global_keywords = gkw;
        PrefabGroup grp;
        grp.id = group_id;
        grp.name = std::string(name);
        auto queue_id = [&](std::uint64_t id, bool need_skin) {
            std::unique_ptr<Entry>& e = m.entries[id];
            if (!e) {
                e = std::make_unique<Entry>();
                e->id = id;
                e->key = hex16(id);
                e->scene_owned = true;
                e->need_skin = need_skin;
                m.reads.push_back(id);
                ++m.c.requested;
            } else {
                e->scene_owned = true;
                const bool skin = need_skin && !e->need_skin;
                if (m.released(*e) || (skin && (e->stage == Stage::Bound || e->stage == Stage::Failed))) {
                    // the renderer released it, or a bound mesh is wanted with its skin
                    e->skin_wanted = e->skin_wanted || skin;
                    m.reread(e, m.renderer.mesh_parts_bound(id));
                    ++m.c.requested;
                } else if (skin && e->stage == Stage::Queued) {
                    e->need_skin = true;
                } else if (skin) {
                    e->skin_wanted = true;
                    e->stale = true;
                }
            }
            if (!is_bound(e->stage)) {
                m.wanted_beside(*e);
                ++e->refs;
                e->prefab_groups.push_back(group_id);
                grp.asset_ids.push_back(id);
                ++grp.remaining;
            }
        };
        for (const auto& [mid, sk] : meshes) queue_id(mid, sk);
        for (const std::uint64_t matid : materials) queue_id(matid, false);
        if (has_extra) {
            const std::uint64_t extra_id = (std::uint64_t{1} << 63) | (++m.next_extra_id);
            auto ex = std::make_unique<Entry>();
            ex->id = extra_id;
            ex->key = hex16(extra_id);
            ex->kind = Kind::ExtraDoc;
            ex->holds_document = true;
            ex->scene_owned = true;
            ex->refs = 1;
            ex->extra = std::make_unique<PreparedExtraDoc>();
            ex->extra->doc = extra_document(expanded, true, false);
            ex->prefab_groups.push_back(group_id);
            m.entries.emplace(extra_id, std::move(ex));
            m.reads.push_back(extra_id);
            ++m.c.requested;
            grp.asset_ids.push_back(extra_id);
            ++grp.remaining;
        }
        if (grp.remaining > 0) {
            m.prefab_groups.emplace(group_id, std::move(grp));
            ++m.c.prefab_binds_async;
            queued_any = true;
        }
    }
    if (queued_any) m.wake.notify_one();
    return queued_any;
}

void StreamedAssets::want_assets(std::span<const std::uint64_t> ids) {
    JAGE_PROFILE_ZONE("stream.assets.want", "renderer");
    Impl& m = *impl_;
    register_graph_schemas();
    const std::map<std::string, int, std::less<>> gkw = m.renderer.materials().global_keywords();
    std::vector<std::pair<std::uint64_t, bool>> answered;
    {
        const std::lock_guard lock(m.mutex);
        m.global_keywords = gkw;

        for (const std::uint64_t id : ids) {
            if (id == 0 || core::is_script_local_id(id)) continue;
            const bool skin = m.renderer.skin_awaited(id);
            std::unique_ptr<Entry>& e = m.entries[id];
            if (!e) {
                e = std::make_unique<Entry>();
                e->id = id;
                e->key = hex16(id);
                e->scene_owned = true;
                e->awaited = true;
                e->need_skin = skin;
                e->refs = 1;
                m.awaited_reads.push_back(id);
                if (m.renderer.coarse_loading()) m.head_requests.push_back({{id}, {}});
                ++m.c.requested;
                ++m.c.assets_awaited;
                ++m.c.assets_pending;
                continue;
            }
            e->scene_owned = true;
            if (e->awaited) continue;
            ++m.c.assets_awaited;
            const bool lacks_skin = skin && !m.renderer.has_skin(id);
            // the renderer asks again only after a release, a reset of its ended ids or for the skin of a mesh bound without: read it again
            if (e->stage == Stage::Failed || m.released(*e) || (lacks_skin && e->stage == Stage::Bound)) {
                e->awaited = true;
                ++e->refs;
                ++m.c.assets_pending;
                e->skin_wanted = e->skin_wanted || lacks_skin;
                m.reread(e, e->stage == Stage::Bound && !m.released(*e));
                ++m.c.requested;
                continue;
            }
            if (e->stage == Stage::Bound || e->stage == Stage::Failed) {
                answered.emplace_back(id, e->stage == Stage::Bound);
                continue;
            }
            m.wanted_beside(*e);
            e->awaited = true;
            ++e->refs;
            ++m.c.assets_pending;
            if (!lacks_skin || e->need_skin) continue;
            if (e->stage == Stage::Queued) e->need_skin = true;
            else { e->skin_wanted = true; e->stale = true; }
        }
    }
    m.tell(answered);
    m.wake.notify_one();
}

void StreamedAssets::want_document(AwaitedDocument&& document) { queue_document(std::move(document), {}); }

void StreamedAssets::queue_document(AwaitedDocument&& document, const std::shared_ptr<SceneBind>& bind) {
    JAGE_PROFILE_ZONE("stream.document.want", "renderer");
    Impl& m = *impl_;
    std::vector<AwaitedDocumentEnd> ended;
    {
        const std::lock_guard lock(m.mutex);
        if (bind) document.serial = (std::uint64_t{1} << 63) | ++m.next_scene_document;
        if (m.documents.contains(document.serial)) return;
        // the parts of an older one of the scene that nobody reads yet
        std::vector<std::uint64_t> replaced;
        if (!bind) for (const auto& [serial, d] : m.documents)
            if (!d.load && !document.scene.empty() && d.scene == document.scene)
                for (const std::uint64_t id : d.parts) if (const Entry* e = m.entry_of(id); e != nullptr && e->stage == Stage::Queued) replaced.push_back(id);
        for (const std::uint64_t id : replaced) { std::erase(m.reads, id); m.end_part(id, ended); }
        if (!bind) std::erase_if(m.held_items, [&m](const auto& h) { return !m.still_bound(h.first, h.second); });
        ++m.c.documents;
        const auto asked = std::make_shared<const AwaitedDocument>(std::move(document));
        DocumentRead& read = m.documents[asked->serial];
        read.scene = asked->scene;
        read.load = bind;
        if (bind) { bind->document_pending = true; bind->pending.fetch_add(1, std::memory_order_relaxed); }
        for (const DocumentPart part : {DocumentPart::First, DocumentPart::Rest}) {
            auto e = Impl::document_part((std::uint64_t{1} << 63) | (++m.next_extra_id), part, asked);
            read.parts.push_back(e->id);
            if (part == DocumentPart::First) { m.reads.push_front(e->id); ++m.first_parts; }
            else m.reads.push_back(e->id);
            ++m.c.requested;
            ++m.c.assets_pending;
            m.entries.emplace(e->id, std::move(e));
        }
    }
    m.tell(std::move(ended));
    m.wake.notify_one();
}

bool StreamedAssets::arrived() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    return std::ranges::any_of(m.uploads, [](const Entry* e) { return e->loaded(); });
}

std::size_t StreamedAssets::assets_pending() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    std::size_t count = std::size_t{m.c.assets_pending} + m.c.ahead_pending;
    if (m.renderer.coarse_loading()) {
        for (const auto& load : m.scene_sets) {
            const auto left = load->pending.load(std::memory_order_relaxed);
            count -= std::min(count, left);
            if (load->document_pending || !m.complete(load->ids, LoadDetail::Coarse, *load->set)) count += std::max<std::size_t>(left, 1);
        }
    }
    return count;
}

std::string StreamedAssets::pending_names() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    std::vector<std::string> names;
    for (const auto& [id, g] : m.prefab_groups) names.push_back(g.name.empty() ? hex16(id) : g.name);
    std::sort(names.begin(), names.end());
    std::vector<std::string> assets;
    for (const auto& [id, e] : m.entries) if (e->awaited || !e->ahead_groups.empty()) assets.push_back(e->key);
    for (const auto& [serial, d] : m.documents) assets.push_back("the scene " + (d.scene.empty() ? std::string("document") : d.scene));
    std::sort(assets.begin(), assets.end());
    names.insert(names.end(), assets.begin(), assets.end());
    std::string out;
    const std::size_t shown = std::min<std::size_t>(names.size(), 8);
    for (std::size_t i = 0; i < shown; ++i) {
        if (i != 0) out += ", ";
        out += names[i];
    }
    if (names.size() > shown) out += ", and " + std::to_string(names.size() - shown) + " more";
    return out;
}

void StreamedAssets::bind_ahead(std::uint64_t group, std::span<const std::uint64_t> ids) { queue_ahead(group, ids, {}, {}); }

void StreamedAssets::queue_ahead(std::uint64_t group, std::span<const std::uint64_t> ids, const std::shared_ptr<SceneBind>& bind, std::span<const std::uint64_t> skins) {
    JAGE_PROFILE_ZONE("stream.assets.bind-ahead", "renderer");
    Impl& m = *impl_;
    register_graph_schemas();
    const std::map<std::string, int, std::less<>> gkw = m.renderer.materials().global_keywords();
    // what the renderer has bound already is the scenes' from now on, as a prefab's is
    std::vector<std::pair<std::uint64_t, bool>> wanted;  // an id and whether the renderer has it bound (Assets.IsBound)
    for (const std::uint64_t id : ids) {
        if (id == 0 || core::is_script_local_id(id)) continue;
        const bool skin = std::binary_search(skins.begin(), skins.end(), id) && !m.renderer.has_skin(id);
        if (skin || (bind && !m.renderer.asset_bound_now(id)) || !m.renderer.own_bound_for_scenes(id))
            wanted.emplace_back(id, m.renderer.asset_bound_now(id));
    }
    {
        const std::lock_guard lock(m.mutex);
        m.global_keywords = gkw;
        AheadGroup* g = bind ? nullptr : &m.ahead_groups[group];
        if (bind) {
            bind->ids.insert(bind->ids.end(), ids.begin(), ids.end());
            for (const auto id : ids) if (auto* entry = m.entry_of(id)) m.request_detail(*entry, *bind->set);
        }
        if (m.renderer.coarse_loading() && !wanted.empty()) {
            HeadRequest request;
            for (const auto& pair : wanted) if (!pair.second) request.ids.push_back(pair.first);
            if (bind) { request.groups = bind->groups; request.scene = bind; }
            m.head_requests.push_back(std::move(request));
        }
        for (const auto& [id, held] : wanted) {
            std::unique_ptr<Entry>& e = m.entries[id];
            if (!e) {
                e = std::make_unique<Entry>();
                e->id = id;
                e->key = hex16(id);
                m.reads.push_back(id);
                ++m.c.requested;
            } else if (!bind && std::find(e->ahead_groups.begin(), e->ahead_groups.end(), group) != e->ahead_groups.end()) {
                continue;
            } else if (e->stage == Stage::Failed || m.released(*e) || (bind && e->stage == Stage::Bound && std::binary_search(skins.begin(), skins.end(), id))) {
                m.reread(e, bind && held);
                ++m.c.requested;
            } else if (e->stage == Stage::Bound) {
                if (!held && bind) bind->missing.store(id, std::memory_order_relaxed);
                else if (!held) ++g->failed;
                continue;
            }
            m.wanted_beside(*e);
            e->scene_owned = true;
            e->skin_probe.store(true, std::memory_order_relaxed);
            ++e->refs;
            if (bind) {
                if (!bind->groups || bind->groups->independent.empty() || !m.renderer.coarse_loading()) m.request_detail(*e, *bind->set);
                e->scene_loads.emplace_back(bind);
                bind->pending.fetch_add(1, std::memory_order_relaxed);
                ++m.c.assets_pending;
            } else {
                e->ahead_groups.push_back(group);
                ++g->pending;
                ++m.c.ahead_pending;
            }
        }
    }
    m.wake.notify_one();
}

StreamedAssets::AheadState StreamedAssets::ahead_state(std::uint64_t group) const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.ahead_groups.find(group);
    return it == m.ahead_groups.end() ? AheadState{} : AheadState{it->second.pending, it->second.failed};
}

void StreamedAssets::drop_ahead(std::uint64_t group) {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    for (auto& [id, e] : m.entries) {
        const auto g = std::find(e->ahead_groups.begin(), e->ahead_groups.end(), group);
        if (g == e->ahead_groups.end()) continue;
        e->ahead_groups.erase(g);
        if (e->refs != 0) --e->refs;
        if (m.c.ahead_pending != 0) --m.c.ahead_pending;
    }
    m.ahead_groups.erase(group);
}

bool StreamedAssets::material_change_pending(std::uint64_t id) const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    if (std::find(m.releasing.begin(), m.releasing.end(), id) != m.releasing.end()) return true;
    const auto it = m.entries.find(id);
    if (it == m.entries.end()) return false;
    const Entry& e = *it->second;
    return !is_bound(e.stage) || e.stale || (e.stage == Stage::Bound && e.refs == 0 && e.ours && !e.scene_owned);
}

bool StreamedAssets::ahead_pending(std::uint64_t id) const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.entries.find(id);
    return it != m.entries.end() && !it->second->ahead_groups.empty();
}

void StreamedAssets::hold_prefab_commits(bool on) noexcept { g_hold_prefab_commits.store(on, std::memory_order_relaxed); }
void StreamedAssets::hold_reads(bool on) noexcept { g_hold_reads.store(on, std::memory_order_relaxed); }
void StreamedAssets::keep_models_to(std::uint64_t bytes) noexcept { g_kept_model_bytes.store(bytes, std::memory_order_relaxed); }
void StreamedAssets::hold_reads_for(std::int64_t ns) noexcept {
    g_hold_reads_for_ns.store(ns > 0 ? ns : 0, std::memory_order_relaxed);
    g_hold_reads_until_ns.store(ns > 0 ? platform::monotonic_ns() + ns + 60'000'000'000LL : 0, std::memory_order_relaxed);
}
void StreamedAssets::hold_index_opens(std::int64_t ns, bool ending, bool first) noexcept {
    g_hold_index_ending.store(ending, std::memory_order_relaxed);
    g_hold_index_first.store(first, std::memory_order_relaxed);
    g_hold_index_ns.store(ns > 0 ? ns : 0, std::memory_order_relaxed);
}
bool StreamedAssets::index_open_waits() noexcept { return g_index_opens_wait.load(std::memory_order_relaxed) != 0; }
std::uint64_t StreamedAssets::index_opens_held() noexcept { return g_index_opens_held.load(std::memory_order_relaxed); }
void StreamedAssets::start_read_hold() noexcept {
    if (const std::int64_t ns = g_hold_reads_for_ns.load(std::memory_order_relaxed); ns > 0) g_hold_reads_until_ns.store(platform::monotonic_ns() + ns, std::memory_order_relaxed);
}
void StreamedAssets::set_foreign_reader(void (*read)(std::uint64_t, std::string_view)) noexcept { g_foreign_reader.store(read, std::memory_order_release); }
void StreamedAssets::set_skin_reader(void (*read)(std::uint64_t, const std::vector<std::string>&)) noexcept { g_skin_reader.store(read, std::memory_order_release); }
void StreamedAssets::slow_derivations(std::int64_t ns) noexcept { g_slow_derivation_ns.store(ns, std::memory_order_relaxed); }
void StreamedAssets::stall_derivations(std::int64_t ns) noexcept { g_stall_derivation_ns.store(ns, std::memory_order_relaxed); }

assets::KeptModels::Models StreamedAssets::take_kept_models() {
    Impl& m = *impl_;
    {
        // first, so that a read in hand cannot keep its file unseen
        const std::lock_guard lock(m.mutex);
        m.short_of_memory = true;
    }
    assets::KeptModels::Models models = m.kept_models.take_all();
    m.wake.notify_one();
    return models;
}

std::size_t StreamedAssets::prefabs_pending() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    return m.prefab_groups.size();
}

std::string StreamedAssets::prefabs_pending_names() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    std::vector<std::string> names;
    names.reserve(m.prefab_groups.size());
    for (const auto& [id, g] : m.prefab_groups) names.push_back(g.name.empty() ? hex16(id) : g.name);
    std::sort(names.begin(), names.end());
    std::string out;
    const std::size_t shown = std::min<std::size_t>(names.size(), 8);
    for (std::size_t i = 0; i < shown; ++i) {
        if (i != 0) out += ", ";
        out += names[i];
    }
    if (names.size() > shown) out += ", and " + std::to_string(names.size() - shown) + " more";
    return out;
}


bool StreamedAssets::hurry_material_metadata(std::uint64_t material_id) {
    JAGE_PROFILE_ZONE("stream.prefab.hurry_material", "renderer");
    Impl& m = *impl_;
    if (m.renderer.material_asset(material_id) != nullptr || m.renderer.graph_material_asset(material_id) != nullptr) return true;
    const std::int64_t t0 = platform::monotonic_ns();
    std::string key = hex16(material_id);
    bool have_material = false, have_graph = false;
    MaterialAsset mat_copy;
    std::shared_ptr<GraphMaterialSource> graph_src;
    core::json::Value graph_mat;
    bool need_local_read = false;
    {
        std::unique_lock lock(m.mutex);
        // the entry by id, again after the wait: a read that ends while it waits may renew it into a new one
        Entry* e = m.entry_of(material_id);
        if (e == nullptr) return false;
        if (e->stage == Stage::Reading) {
            ++m.c.hurry_waits;
            const core::LoadWait held("a read of an asset a script asked for");
            m.moved.wait(lock, [&] { const Entry* x = m.entry_of(material_id); return x == nullptr || x->stage != Stage::Reading || m.stop; });
            if ((e = m.entry_of(material_id)) == nullptr) return false;
        }
        if (e->stage == Stage::Decoding || e->stage == Stage::Bound) {
            if (e->kind == Kind::Material) { mat_copy = e->material; have_material = true; }
            else if (e->kind == Kind::GraphMaterial && e->prepared_graph.source) {
                graph_src = e->prepared_graph.source;
                graph_mat = e->prepared_graph.material;
                have_graph = true;
            }
        } else if (e->stage == Stage::Queued) {
            need_local_read = true;
        }
    }
    if (need_local_read && m.first_opening()) {
        m.open_hurry();
        const assets::KeepModels keep(m.kept_models);
        const auto rec = m.hurry_db->find(assets::AssetId{material_id});
        std::string text, err;
        core::json::Value v;
        core::json::ParseError perr;
        if (rec != nullptr && rec->path.ends_with(".json") && platform::read_text(m.hurry_db->checked_file(rec->path), text) && core::json::parse(text, v, perr)) {
            if (material_json_kind(v) == MaterialJsonKind::Graph) {
                const core::json::Value* gref = v.find("graph");
                if (gref != nullptr && gref->type() == core::json::Type::String && !gref->as_string().empty()) {
                    auto src = std::make_shared<GraphMaterialSource>();
                    src->assets_dir = m.hurry_db->assets_dir();
                    src->guids = m.hurry_guids;
                    if (src->load(m.hurry_db->checked_file(gref->as_string()), err)) {
                        graph_src = std::move(src);
                        graph_mat = std::move(v);
                        have_graph = true;
                    }
                }
            } else {
                have_material = mat_copy.from_json(v, err);
            }
        } else if (assets::ModelMaterial mm; rec == nullptr && assets::load_model_material(*m.hurry_db, assets::AssetId{material_id}, mm, err)) {
            mat_copy = MaterialAsset::from_model_material(mm.material, mm.model_path);
            have_material = true;
        }
    }
    if (have_material) m.renderer.bind_material_asset(material_id, key, mat_copy);
    else if (have_graph) m.renderer.bind_graph_material_asset(material_id, std::move(graph_src), graph_mat, key);
    if (have_material || have_graph) {
        m.renderer.note_material_values(material_id);
        const std::int64_t elapsed = platform::monotonic_ns() - t0;
        const std::lock_guard lock(m.mutex);
        ++m.c.prefab_hurries;
        m.c.prefab_hurry_ns += elapsed;
        return true;
    }
    return m.renderer.material_asset(material_id) != nullptr || m.renderer.graph_material_asset(material_id) != nullptr;
}

bool StreamedAssets::hurry_mesh_bounds(std::uint64_t mesh_id, schema::Vec3& min, schema::Vec3& max) {
    JAGE_PROFILE_ZONE("stream.prefab.hurry_bounds", "renderer");
    Impl& m = *impl_;
    const std::int64_t t0 = platform::monotonic_ns();
    bool have_bounds = false;
    bool need_local_read = false;
    {
        std::unique_lock lock(m.mutex);
        Entry* e = m.entry_of(mesh_id);
        if (e == nullptr) return false;
        if (e->stage == Stage::Reading) {
            ++m.c.hurry_waits;
            const core::LoadWait held("a read of an asset a script asked for");
            m.moved.wait(lock, [&] { const Entry* x = m.entry_of(mesh_id); return x == nullptr || x->stage != Stage::Reading || m.stop; });
            if ((e = m.entry_of(mesh_id)) == nullptr) return false;
        }
        if (e->bounds_ready) {
            min = e->bounds_min;
            max = e->bounds_max;
            have_bounds = true;
        } else if (e->stage == Stage::Queued || e->waits_for_other) {
            need_local_read = true;
        }
    }
    if (need_local_read && m.first_opening()) {
        m.open_hurry();
        const assets::KeepModels keep(m.kept_models);
        std::vector<assets::MeshPrimitive> prims;
        core::Sha256 hash;
        std::string err;
        if (assets::load_model_primitives(*m.hurry_db, assets::AssetId{mesh_id}, prims, hash, err)) {
            have_bounds = compute_mesh_bounds(prims, min, max);
        }
    }
    if (have_bounds) {
        const std::int64_t elapsed = platform::monotonic_ns() - t0;
        const std::lock_guard lock(m.mutex);
        ++m.c.prefab_hurries;
        m.c.prefab_hurry_ns += elapsed;
    }
    return have_bounds;
}

std::uint64_t StreamedAssets::Impl::upload_batch(bool urgent, std::uint64_t spent) {
    Impl& m = *this;
    const std::int64_t ends = urgent ? std::exchange(until, FrameTime::kWhole) : until;
    std::vector<Entry*> queue;
    std::vector<std::uint64_t> open_models;
    std::uint64_t parts_to = std::numeric_limits<std::uint64_t>::max();
    {
        const std::lock_guard lock(m.mutex);
        queue = m.uploads;
        if (!m.parts_in_hand.empty()) parts_to = *m.parts_in_hand.begin();
        if (!urgent) open_models = m.models_open(true);
        (void)std::stable_partition(queue.begin(), queue.end(), [](const Entry* e) { return e->published; });
    }
    bool prefab_work = false, part_waits = false;
    std::vector<Entry*> finished, dropped, again, lost, awaiting;
    for (Entry* e : queue) {
        // documents bind in the order they were asked for
        const bool part = e->document != 0;
        part_waits = part_waits || (part && e->part_turn > parts_to);
        if (!e->loaded() || (part && part_waits)) { part_waits = part_waits || part; continue; }
        if (urgent) m.wait_copies(*e);
        bool has_prefab = false, due = false;
        std::function<void()> publish;
        {
            const std::lock_guard lock(m.mutex);
            if (e->refs == 0 && !e->scene_owned) { dropped.push_back(e); continue; }
            if (!urgent && (!Impl::copies_ended(*e) || (e->waits_for_other && !e->bound_by_other && !e->other.expired()))) { part_waits = part_waits || part; continue; }
            // its pose is the new skin's already, or the rest of its model goes in with this step
            due = e->published || e->model != 0;
            const bool again_first = Impl::copies_failed(*e);
            if (!urgent && !again_first && std::ranges::find(open_models, e->model) != open_models.end()) continue;
            // An urgent drain bypasses the test hold for the whole queue, including other chunks.
            if (!urgent && !again_first && !e->published && (Impl::held_back(*e) || e->publish)) { part_waits = part_waits || part; continue; }
            if (!urgent && m.waits_for_targets(*e)) continue;
            if (e->publish && !again_first) { publish = std::exchange(e->publish, nullptr); e->published = due = true; }
            has_prefab = !e->prefab_groups.empty();
        }
        if (publish) publish();  // an urgent drain runs on the owner's thread
        if (part && m.passed_freed(*e)) { again.push_back(e); part_waits = true; continue; }
        if (!due && !finished.empty() && platform::monotonic_ns() >= until) break;
        const std::uint64_t before = spent;
        const std::int64_t step_ends = due ? std::exchange(until, FrameTime::kWhole) : until;
        const bool done = m.upload_one(*e, spent, urgent);
        until = step_ends;
        m.renderer.textures().withdraw_offers();
        if (has_prefab && (spent > before || done)) prefab_work = true;
        if (e->lost) { lost.push_back(e); continue; }
        if (!done && !e->ahead.empty()) { awaiting.push_back(e); continue; }  // uploaded, it waits for its pipelines alone
        if (!done) break;
        finished.push_back(e);
    }
    until = ends;
    std::vector<std::uint64_t> done_groups;
    std::vector<std::pair<std::uint64_t, bool>> ended;
    std::vector<AwaitedDocumentEnd> ended_documents;
    std::vector<std::uint8_t> held;
    bool room = false;
    held.reserve(finished.size());
    for (const Entry* e : finished) held.push_back(m.renderer.asset_bound_now(e->id) ? 1 : 0);
    {
        const std::lock_guard lock(m.mutex);
        m.leave_uploads({&finished, &again, &dropped, &lost});
        for (std::size_t i = 0; i < finished.size(); ++i) {
            Entry* e = finished[i];
            ++m.c.prepared;
            if (e->document != 0) {
                if (e->stale) m.scene_changes.add(m.prefab_changes);
                m.end_part(e->id, ended_documents);
                continue;
            }
            m.levels_due = m.levels_due || e->levels_later;
            m.bound(*e);
            m.complete_prefab_groups_locked(*e, done_groups);
            m.end_awaited(*e, ended, true, held[i] != 0);
            if (!e->stale) continue;
            if (e->kind == Kind::Environment) m.renew_environment(e->id);
            else if (e->kind != Kind::ExtraDoc) m.renew(e->id);
            else { e->stale = false; m.scene_changes.add(m.prefab_changes); }
        }
        // what is no longer bound is read, not passed by once more
        if (!again.empty()) std::erase_if(m.held_items, [&m](const auto& h) { return !m.still_bound(h.first, h.second); });
        for (Entry* e : again) {
            if (e->cpu_bytes != 0) m.sub_prepared_bytes(e->cpu_bytes);
            std::unique_ptr<Entry>& slot = m.entries.at(e->id);
            const std::uint64_t id = e->id;
            slot = Impl::document_part(id, e->extra->part, e->extra->asked);
            m.reads.push_front(id);
        }
        if (!m.prefab_changes.ids.empty() && std::ranges::none_of(m.entries, [](const auto& e) { return e.second->holds_document && e.second->stale; })) m.prefab_changes = {};
        for (Entry* e : awaiting) room = m.unreserve(*e) || room;
        const auto drop_partial = [&m](Entry* e) {
            if (e->cpu_bytes != 0) { m.sub_prepared_bytes(e->cpu_bytes); e->cpu_bytes = 0; }
            TextureStore::TouchLog partial;
            for (const std::string& k : e->touched.added)
                if (std::none_of(m.uploads.begin(), m.uploads.end(), [&](const Entry* o) { return o->loaded() && std::any_of(o->textures.begin(), o->textures.end(), [&](const Texture& t) { return t.key == k; }); }))
                    partial.added.push_back(k);
            m.renderer.drop_streamed_textures(partial);
        };
        for (Entry* e : dropped) {
            drop_partial(e);
            m.forget(m.entries.find(e->id));
        }
        for (Entry* e : lost) {
            drop_partial(e);
            const auto it = m.entries.find(e->id);
            if (e->refs == 0 && !e->scene_owned) m.forget(it);
            else m.read_again(it->second, !e->waits_for_other || !e->other.expired());
        }
        if (prefab_work) ++m.c.prefab_upload_frames;
        m.c.prefab_groups_uploaded += done_groups.size();
        m.groups_uploaded.store(m.c.prefab_groups_uploaded, std::memory_order_relaxed);
        m.c.upload_bytes += spent + std::exchange(m.handed_bytes, 0);
    }
    m.tell(ended);
    m.tell(std::move(ended_documents));
    m.renderer.textures().end_hand_over();
    if ((prefab_work || !done_groups.empty()) && m.renderer.textures().has_staged()) m.renderer.submit_texture_uploads();
    for (const std::uint64_t gid : done_groups) m.renderer.bound_entity_group(gid);
    if (room || !finished.empty() || !dropped.empty() || !again.empty() || !lost.empty()) m.wake.notify_one();
    return spent;
}

void StreamedAssets::upload(const FrameTime& time) {
    JAGE_PROFILE_ZONE("stream.assets.upload", "renderer");
    Impl& m = *impl_;
    if (!m.renderer.device().takes_work()) return;
    m.until = time.until();
    m.renderer.textures().mip_deadline(m.until);
    m.take_order();
    const std::int64_t cpu0 = platform::thread_cpu_ns();
    m.adopt();
    m.recorded = time.recorded;
    m.covered = time.covered;
    m.loaders.pace(time.covered ? LoaderThreads::Pace::Covered : LoaderThreads::Pace::Beside);
    std::uint64_t copied = 0;
    if (m.renderer.coarse_loading()) {
        const auto bytes = m.renderer.textures().load_details(m.loaders, m.until);
        if (m.loaders.uploads()) m.handed_bytes += bytes;
        else copied = bytes;
    }
    std::uint64_t spent = m.upload_batch(false, copied);
    m.proxy_step(spent);
    m.level_step(spent);
    if (!m.renderer.textures().streaming_) m.loaders.apply_ranks();
    if (m.renderer.coarse_loading()) {
        const std::lock_guard lock(m.mutex);
        std::erase_if(m.scene_sets, [&](const auto& bind) {
            return !bind->document_pending && !bind->pending.load(std::memory_order_relaxed) &&
                m.complete(bind->ids, LoadDetail::Coarse, *bind->set);
        });
        m.head_materials.merge(*m.changed_heads);
        m.changed_heads->clear();
        std::erase_if(m.head_materials, [&](auto id) {
            auto* entry = m.entry_of(id);
            if (!entry || entry->stage != Stage::Bound || entry->freed) return true;
            m.check_textures(*entry);
            return !entry->textures_pending;
        });
    }
    if (ImpostorsBeside* beside = m.renderer.impostors_beside(); beside != nullptr) beside->upload(m.until, spent);
    {
        const std::lock_guard lock(m.mutex);
        m.c.frame_bytes = spent;
        m.c.frame_bytes_peak = std::max(m.c.frame_bytes_peak, spent);
    }
    if (LoadUploads* uploads = m.loaders.uploads(); uploads != nullptr) {
        uploads->trim();
        core::counter("stream-copies-in-flight", "renderer", static_cast<std::int64_t>(uploads->stats().in_flight));
    }
    m.free_unwanted();
    m.free_pictures();
    m.renderer.sweep_released();
    m.drop_asides();
    const std::int64_t took = platform::thread_cpu_ns() - cpu0;
    const std::lock_guard lock(m.mutex);
    m.c.frame_ns = took;
    m.c.frame_ns_peak = std::max(m.c.frame_ns_peak, took);
    if (time.left_ns != FrameTime::kWhole) core::counter("stream-upload-left-ns", "renderer", time.left_ns);
    core::counter("stream-upload-bytes", "renderer", static_cast<std::int64_t>(spent));
    core::counter("stream-gpu-resident", "renderer", static_cast<std::int64_t>(m.c.resident_bytes));
}

void StreamedAssets::want_proxies(std::uint32_t chunk, std::string key, std::vector<std::uint8_t>&& package, std::span<const std::uint8_t> index, std::vector<std::span<const std::uint8_t>> cells) {
    Impl& m = *impl_;
    auto p = std::make_unique<ProxySet>();
    ProxySet* raw = p.get();
    p->chunk = chunk;
    p->key = std::move(key);
    p->package = std::move(package);
    p->index = index;
    p->cells = std::move(cells);
    const std::lock_guard lock(m.mutex);
    if (const auto it = m.proxy_of.find(chunk); it != m.proxy_of.end()) m.proxy_drops.push_back(it->second);
    const std::uint64_t id = ++m.proxy_serial;
    m.proxy_of[chunk] = id;
    m.proxy_queue.push_back(id);
    ++m.c.proxy_sets;
    m.proxy_sets.emplace(id, std::move(p));
    m.loaders.run(raw, [raw, &m](LoadUploads::Batch* batch, LoadUploads::Wait wait) {
        prepare_proxy_set(*raw);
        std::vector<LoadedPart> made;
        if (batch != nullptr && raw->ok)
            for (const Renderer::PreparedHlodProxy& x : raw->prepared) {
                made.emplace_back(m.renderer).mesh = HeadReads::load_mesh(m.renderer.meshes(), raw->key, *batch, {&x.lod, 1}, wait);
                if (!made.back().mesh.valid()) { made.clear(); break; }
            }
        const std::uint64_t held = raw->package.size() + raw->bytes;
        const std::lock_guard lock(m.mutex);
        raw->made = std::move(made);
        raw->held = held;
        m.hold(static_cast<std::int64_t>(held));
        raw->read = true;
        m.moved.notify_all();
    });
}

bool StreamedAssets::proxies_ready(std::uint32_t chunk) const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.proxy_of.find(chunk);
    if (it == m.proxy_of.end()) return true;
    const auto p = m.proxy_sets.find(it->second);
    return p == m.proxy_sets.end() || is_bound(p->second->stage);
}

void StreamedAssets::finish_proxies(std::uint32_t chunk) {
    JAGE_PROFILE_ZONE("stream.proxies.finish", "renderer");
    Impl& m = *impl_;
    ProxySet* p = nullptr;
    {
        const std::lock_guard lock(m.mutex);
        const auto it = m.proxy_of.find(chunk);
        if (it == m.proxy_of.end()) return;
        const auto s = m.proxy_sets.find(it->second);
        if (s == m.proxy_sets.end() || is_bound(s->second->stage)) return;
        p = s->second.get();
    }
    const core::LoadWait held("a streamed chunk's far-field set");
    m.loaders.first(p);
    {
        const LoaderThreads::Hurry hurry(m.loaders);
        std::unique_lock lock(m.mutex);
        m.moved.wait(lock, [p] { return p->read; });
    }
    for (const LoadedPart& x : p->made) m.loaders.wait(x.mesh.ticket);
    std::uint64_t spent = 0;
    m.until = FrameTime::kWhole;
    (void)m.upload_proxies(*p, spent);
    const std::lock_guard lock(m.mutex);
    std::erase(m.proxy_queue, m.proxy_of[chunk]);
    ++m.c.proxy_sets_hurried;
}

void StreamedAssets::drop_proxies(std::uint32_t chunk) {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    const auto it = m.proxy_of.find(chunk);
    if (it == m.proxy_of.end()) return;
    m.proxy_drops.push_back(it->second);
    m.proxy_of.erase(it);
}

std::uint64_t StreamedAssets::bound_count() const noexcept { return impl_->published_bound.load(std::memory_order_relaxed); }
std::uint64_t StreamedAssets::prefab_groups_uploaded() const noexcept { return impl_->groups_uploaded.load(std::memory_order_relaxed); }

StreamedAssetCounters StreamedAssets::counters() const {
    const Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    StreamedAssetCounters out = m.c;
    out.in_flight = 0;
    for (const auto& [id, e] : m.entries) if (!is_bound(e->stage)) { if (e->refs != 0) ++out.in_flight; if (e->replace) ++out.replacing; }
    if (m.adopting || !m.scene_changes.ids.empty() || !m.scene_changes.names.empty() || !m.environment_changed.empty()) ++out.replacing;
    if (m.beside == Impl::Beside::Refresh || m.beside == Impl::Beside::Refreshing || m.beside == Impl::Beside::Refreshed) ++out.replacing;
    for (const Entry* e : m.uploads) if (e->loaded()) ++out.ready;
    if (LoadUploads* uploads = m.loaders.uploads(); uploads != nullptr) out.copies_in_flight = uploads->stats().in_flight;
    out.proxy_in_flight = static_cast<std::uint32_t>(m.proxy_queue.size());
    out.prefabs_pending = static_cast<std::uint32_t>(m.prefab_groups.size());
    out.derivations_started = m.derivations_started.load(std::memory_order_relaxed);
    out.derivations_ended = m.derivations_ended.load(std::memory_order_relaxed);
    out.derivations_running = m.derivations_running.load(std::memory_order_relaxed);
    out.derivation_work = assets::derivation_work();
    out.prefab_prepared_bytes = m.prepared->now();
    out.prefab_prepared_peak_bytes = m.prepared->peak();
    return out;
}

}  // namespace jage::renderer
