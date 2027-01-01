#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/model_reads.hpp"
#include "jage/renderer/frame_time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/load_set.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

namespace jage::streaming { class WorldIndex; }

namespace jage::assets {
class Database;
class DerivationCache;
class Manifest;
struct AssetRecord;
struct MeshPrimitive;
}

// The assets of a streamed world's chunks and async prefab binds (manual 15, "Streamed chunk assets"):
// read on jage-stream-assets, decoded on jobs, uploaded by the render thread within a shared byte budget per frame.
namespace jage::renderer {

struct StreamedAssetCounters {
    std::uint64_t requested = 0, prepared = 0, bound = 0, released = 0, failed = 0, synchronous = 0, foreign = 0;
    std::uint64_t upload_bytes = 0;                      // every byte uploaded so far
    std::uint64_t frame_bytes = 0, frame_bytes_peak = 0;  // the last upload step's bytes and the most one step uploaded
    std::int64_t frame_ns = 0, frame_ns_peak = 0;         // the last upload step's thread CPU and the most one took
    std::uint64_t resident_bytes = 0, resident_peak = 0;  // GPU bytes of the streamed assets bound
    std::uint32_t meshes = 0, materials = 0;              // bound now
    std::uint32_t in_flight = 0;                          // wanted and not bound yet
    std::uint32_t ready = 0;                              // read and decoded, for the next upload steps
    std::uint64_t hurried = 0;                            // chunks bound whole on the frame thread (block-if-late)
    std::uint64_t renewed = 0;                            // bound assets a release or an edit changed, read again
    std::uint64_t replaced = 0;                           // of them bound in the place of what they had bound
    std::uint32_t replacing = 0;                          // of them still drawn as before; one more while a changed index is read
    // far-field proxy sets: asked for, bound, failed, bound whole on the frame thread, their uploads, GPU bytes and CPU bytes held
    std::uint64_t proxy_sets = 0, proxy_sets_bound = 0, proxy_sets_failed = 0, proxy_sets_hurried = 0, proxy_upload_bytes = 0;
    std::uint64_t proxy_gpu_bytes = 0, proxy_gpu_peak = 0, proxy_cpu_bytes = 0, proxy_cpu_peak = 0;
    std::uint32_t proxy_in_flight = 0;  // sets asked for and not bound or failed yet
    // async prefab bind groups (manual 15, "Async prefab binding")
    std::uint64_t prefab_binds_async = 0;
    std::uint64_t prefab_groups_uploaded = 0;  // async prefab groups whose last asset an upload step bound: they draw from the next frame
    std::uint64_t prefab_upload_frames = 0;
    std::uint64_t prefab_hurries = 0;
    std::int64_t prefab_hurry_ns = 0;
    std::uint64_t prefab_prepared_bytes = 0, prefab_prepared_peak_bytes = 0;
    std::uint32_t prefabs_pending = 0;
    std::uint64_t hurry_waits = 0;  // hurries that waited for the reader to finish their asset's read
    std::uint64_t reads_held = 0;   // reads parked by hold_reads
    std::uint64_t assets_awaited = 0;  // ids the renderer asked for through want_assets
    std::uint32_t assets_pending = 0;  // of them not ended yet, with the two parts of each want_document
    std::uint64_t documents = 0;       // want_document's calls
    std::uint64_t document_items_read = 0, document_items_held = 0;  // what their parts read, and passed by because it was bound and had not changed
    // derivations into the project's cache that it did not hold (a texture, a terrain slice, a mesh): begun, ended, running now
    std::uint64_t derivations_started = 0, derivations_ended = 0;
    std::uint32_t derivations_running = 0;
    std::uint64_t derivation_work = 0;  // assets::derivation_work: work done inside the process's derivations
    // textures the loader threads made beside the frames, their texels, and what of every loader's staging has not arrived (manual 15, "Loader threads")
    std::uint64_t textures_loaded = 0, loaded_bytes = 0, copies_in_flight = 0;
    std::uint64_t textures_read = 0, textures_shared = 0;  // textures read for a material, and those another material or a scene had read (manual 15, "Texture reads")
    std::uint64_t levels_added = 0;    // meshes whose levels came after they drew (manual 15, "Levels beside the frames")
    std::uint32_t levels_pending = 0;  // of them still without
    std::uint64_t ahead_bytes = 0;     // bytes of the assets bound ahead for Assets.Bind groups
    std::uint32_t ahead_pending = 0;   // ids of open Assets.Bind groups not ended yet
};

// How the texture store's keys of these project files begin: with a file's path, its id or its legacy id. Sorted by key.
[[nodiscard]] std::vector<Renderer::StoreName> texture_store_names(const assets::Manifest& manifest, std::span<const std::string> paths);

class StreamedAssets {
public:

    // `renderer` and `project` must outlive it; the asset database is its own, opened by start.
    StreamedAssets(Renderer& renderer, scene::Project& project);
    ~StreamedAssets();  // stops its thread and waits for its jobs; what it bound stays in the renderer
    StreamedAssets(const StreamedAssets&) = delete;
    StreamedAssets& operator=(const StreamedAssets&) = delete;

    // The project's asset database twice (the reader's, the callers') and its graph guids: opened on any thread, handed to `start`.
    struct Databases {
        std::unique_ptr<scene::Project> project;
        std::shared_ptr<assets::Database> reader;
        std::unique_ptr<assets::Database> callers;
        std::shared_ptr<const GraphGuidMap> guids;
    };
    [[nodiscard]] static bool open_databases(const scene::Project& project, Databases& out, std::string& error);
    [[nodiscard]] bool start(std::string& error);  // opens them here: for a thread that draws no frame
    [[nodiscard]] bool start(Databases&& databases, std::string& error);
    // For a thread that draws: returns at once, the reader opens the databases before its first read.
    [[nodiscard]] bool start_beside(std::string& error);
    // Once a frame on the owner's thread, no frame recording. False: the databases did not open and nothing asked for here will come.
    [[nodiscard]] bool poll(std::string& error);
    void refresh_beside();  // `refresh` over an index the reader opens; a `poll` takes it over
    [[nodiscard]] bool index_under_way() const;  // that `poll` is still to come
    // The first half of the end, without a wait: nothing further begins, and once `closed` is true the destructor waits for nothing. The thread that calls `upload` calls it, or one behind the render gate.
    void close();
    [[nodiscard]] bool closed() const;
    [[nodiscard]] std::shared_ptr<const void> take_databases();  // of a closed one, its project with them: any thread may free them
    [[nodiscard]] const scene::Project* project() const noexcept;  // its own instance, once started: it lives as long as its threads
    void set_world_materials(const streaming::WorldIndex& index);
    // Main-thread access to the project's derivation cache opened by start().
    [[nodiscard]] assets::DerivationCache* derivations() noexcept;
    void set_texture_profile(std::string profile);  // empty: built table's profile else desktop
    void set_impostor_grid(const RenderSettings& settings) noexcept;  // the view grid of the impostors whose component leaves it 0
    // A project edit can open the database here. A live release passes the fetch thread's database.
    [[nodiscard]] bool refresh(std::string& error);
    [[nodiscard]] bool refresh(std::shared_ptr<assets::Database> fresh, std::string& error);
    // A refresh also replaces what the scenes bound of the changed files beside this streamer: skies, volume profiles with their pictures,
    // probes, cookies, materials, a caller's textures and, unless the caller swaps them itself, sprite pages. One streamer of a renderer does it.
    void set_follows_scenes(bool on, bool sprite_pages = true);
    // For a loose project nobody else imports: the reader looks for changed files itself, imports them and takes each published index over.
    void watch_project();
    // Whether a refresh then replaces all that is bound of the changed assets: false for a mesh or a material that a caller bound itself.
    // `ids` and `names` (texture_store_names of the files) are sorted.
    [[nodiscard]] bool replaces(std::span<const std::uint64_t> ids, std::span<const Renderer::StoreName> names) const;
    // The frame thread: a chunk names its assets; an asset the renderer had bound before is no streamed one and counts as bound.
    void want(std::uint32_t chunk, std::span<const std::uint64_t> ids);
    [[nodiscard]] bool ready(std::uint32_t chunk) const;
    [[nodiscard]] bool ready(std::uint32_t chunk, LoadDetail detail) const;
    [[nodiscard]] bool ready(std::span<const std::uint64_t> ids, LoadDetail detail) const;
    [[nodiscard]] LoadWaiter wait(std::uint32_t chunk, LoadDetail detail) const;
    [[nodiscard]] LoadWaiter wait(std::span<const std::uint64_t> ids, LoadDetail detail) const;
    void want(std::uint32_t chunk, std::span<const std::uint64_t> ids, std::shared_ptr<const LoadGroups> groups);
    // Position takes x and z in the current world frame, as on a Transform.
    struct Place { std::uint64_t world; std::uint32_t chunk; double x, z; bool position; };
    using PlaceQuery = std::function<bool(Place, LoadDetail)>;
    void set_place_query(PlaceQuery query);
    [[nodiscard]] bool ready(Place place, LoadDetail detail) const;
    [[nodiscard]] LoadWaiter wait(Place place, LoadDetail detail) const;
    void release(std::uint32_t chunk);  // the chunk's references dropped; what nothing names goes at the next upload step
    void prefer(std::uint32_t chunk);  // its queued reads go to the front; returns at once
    // The frame thread with no frame recording (behind the render gate): the chunk's assets read, decoded and uploaded now.
    void finish(std::uint32_t chunk);
    // The owner thread: registers the material schema types of the shader graph materials read since the last call (a
    // registration is the owner's act; the reader prepares the graph and the render thread commits it).
    void register_graph_schemas();
    // A scene job collects the draws and the document beside them. Poll behind the render gate until both have arrived.
    struct ScenePlan {
        std::vector<std::uint64_t> ids, skins;
        std::shared_ptr<const LoadGroups> groups;
        std::shared_ptr<const LoadSet> set;
        std::shared_ptr<const scene::Document> extra;
        std::string name;
        bool far_field = false;
    };
    struct SceneBind;
    [[nodiscard]] static std::shared_ptr<const ScenePlan> prepare_scene(const scene::Project& project, const scene::Document& expanded);
    [[nodiscard]] bool ready(const std::shared_ptr<SceneBind>& bind, LoadDetail detail) const;
    [[nodiscard]] LoadWaiter wait(const std::shared_ptr<SceneBind>& bind, LoadDetail detail) const;
    [[nodiscard]] bool scene_pending(const std::shared_ptr<SceneBind>& bind) const;
    [[nodiscard]] bool poll_scene(const ScenePlan& plan, std::shared_ptr<SceneBind>& bind, const RenderSettings& settings, std::string& error);
    // Async prefab document binding: queues every unbound mesh/material of `expanded` under `group_id` (AssetOwner::Scenes);
    // returns true when async work was queued (caller holds entities under `group_id` until atomic release on commit), false when already bound.
    [[nodiscard]] bool want_prefab_document(std::uint64_t group_id, std::string_view name, const scene::Document& expanded);
    [[nodiscard]] std::size_t prefabs_pending() const;
    [[nodiscard]] std::string prefabs_pending_names() const;
    // The frame thread behind the gate: unbound ids a drawn component names, read and uploaded as a prefab's and answered by one
    // Renderer::finish_awaited_asset each; one the renderer released or whose read failed before is read again.
    void want_assets(std::span<const std::uint64_t> ids);
    // The same thread: what a scene's document names beside those ids. Camera targets and volume profiles are read before anything queued
    // and bound before the next material, the rest after it; one Renderer::finish_awaited_document at the end of both.
    void want_document(AwaitedDocument&& document);
    [[nodiscard]] std::size_t assets_pending() const;
    [[nodiscard]] bool arrived() const;  // any thread: a loaded asset waits for the next upload step
    // The model files held between the reads of their assets: the caller frees them. What later reads bring in again goes with the last of those, once no levels are wanted.
    [[nodiscard]] assets::KeptModels::Models take_kept_models();
    // Assets.Bind (manual 22): `ids` bound ahead of their first use under `group`, read and uploaded as want_assets does; an id the
    // renderer has bound already is owned for the scenes and counts as done. The frame thread behind the gate.
    void bind_ahead(std::uint64_t group, std::span<const std::uint64_t> ids);
    struct AheadState { std::uint32_t pending = 0, failed = 0; };
    [[nodiscard]] AheadState ahead_state(std::uint64_t group) const;
    void drop_ahead(std::uint64_t group);  // the group's references go; what it read stays bound for the scenes
    [[nodiscard]] bool ahead_pending(std::uint64_t id) const;  // an open group waits for the id
    [[nodiscard]] bool material_change_pending(std::uint64_t id) const;
    // The pending prefabs' names, then the pending assets' ids, eight at most.
    [[nodiscard]] std::string pending_names() const;
    // A test's fault (the player's JAGE_PLAYER_HOLD_PREFABS): while on, no prefab group of any streamer commits and no awaited or
    // ahead-bound asset is uploaded, so they stay pending.
    static void hold_prefab_commits(bool on) noexcept;
    // A test's fault: while on, the reader parks every asset it takes at Reading, before reading its files.
    static void hold_reads(bool on) noexcept;
    static void hold_reads_for(std::int64_t ns) noexcept;  // the same until `ns` after start_read_hold (JAGE_PLAYER_HOLD_STREAM_READS_MS); 0 ends it
    // A test's bound of the model files kept between reads, for the streams made after it; 0 for what there is room for.
    static void keep_models_to(std::uint64_t bytes) noexcept;
    static void start_read_hold() noexcept;               // the spawn hold's start: a hold_reads_for runs from here (at most 60 s after it was set otherwise)
    // For tests: the reader's opening of a changed index takes `ns` longer, with `ending` also in a stream that closes, with `first` also its first one; 0 ends it.
    static void hold_index_opens(std::int64_t ns, bool ending = false, bool first = false) noexcept;
    [[nodiscard]] static std::uint64_t index_opens_held() noexcept;  // such openings so far
    [[nodiscard]] static bool index_open_waits() noexcept;           // one is held now

    // Before `start`: called on the reader thread for a mesh of a model imported again, with its new joints. What it returns, if anything,
    // runs in `publish_models`, and the mesh waits for that call.
    struct ReloadedMesh {
        std::string_view folder;
        const assets::AssetRecord& model;
        std::uint64_t mesh;
        std::span<const assets::MeshPrimitive> parts;
        const std::vector<std::string>& joints;  // empty for a mesh without a skin
    };
    using ModelReader = std::function<std::function<void()>(const ReloadedMesh& changed)>;
    void set_model_reader(ModelReader reader);
    // The owner's thread, between a frame's extraction and its upload step: the poses go over to the changed models whose meshes are ready,
    // and that step binds these whatever its budget, so mesh and pose change with the same frame. Without a reader it does nothing.
    void publish_models();
    // Called on the reader thread, before its chunk is ready, with an asset another part of the engine reads: a document's file, or a take as `<file> clip:<name>`.
    static void set_foreign_reader(void (*read)(std::uint64_t id, std::string_view path)) noexcept;
    // The same with the joints of a mesh whose skin was read.
    static void set_skin_reader(void (*read)(std::uint64_t mesh, const std::vector<std::string>& joints)) noexcept;
    // Tests' faults (manual 26), one derivation at a time: `ns` longer noting work every 50 ms, or stalled without work; 0 is off.
    static void slow_derivations(std::int64_t ns) noexcept;
    static void stall_derivations(std::int64_t ns) noexcept;
    // Same-frame hurry paths for scripts reading material properties/queue or mesh bounds of a pending prefab (0 textures loaded, 0 mips built).
    [[nodiscard]] bool hurry_material_metadata(std::uint64_t material_id);
    [[nodiscard]] bool hurry_mesh_bounds(std::uint64_t mesh_id, schema::Vec3& min, schema::Vec3& max);
    // The render thread after its frame, or the frame thread behind the gate: what is finished goes to the renderer in the order read, then
    // the unreferenced ones are freed.
    void upload(const FrameTime& time = {});
    [[nodiscard]] StreamedAssetCounters counters() const;
    [[nodiscard]] std::uint64_t bound_count() const noexcept;
    [[nodiscard]] std::uint64_t prefab_groups_uploaded() const noexcept;  // the counter of that name, read without the lock

    // The far ring (chapter 15, "Streamed far-field sets"): the frame thread hands a chunk's proxy files (index.json and its cells,
    // views into `package`); a job checks and prepares them, the upload step adds them as set `key` after the chunk assets, in budget.
    void want_proxies(std::uint32_t chunk, std::string key, std::vector<std::uint8_t>&& package, std::span<const std::uint8_t> index, std::vector<std::span<const std::uint8_t>> cells);
    [[nodiscard]] bool proxies_ready(std::uint32_t chunk) const;  // bound, failed, or never asked for
    void finish_proxies(std::uint32_t chunk);  // the frame thread with no frame recording: prepared and added now
    void drop_proxies(std::uint32_t chunk);    // the set leaves the renderer at the next upload step

    struct Impl;

private:
    void queue_document(AwaitedDocument&& document, const std::shared_ptr<SceneBind>& bind);
    void queue_ahead(std::uint64_t group, std::span<const std::uint64_t> ids, const std::shared_ptr<SceneBind>& bind, std::span<const std::uint64_t> skins);
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::renderer
