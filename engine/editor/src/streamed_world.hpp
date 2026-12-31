#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cells_view.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/shader_wait.hpp"
#include "jage/player/chunk_stand_ins.hpp"
#include "jage/player/stream_arrivals.hpp"
#include "jage/renderer/frame_time.hpp"
#include "jage/player/world_start.hpp"
#include "jage/player/world_terrain.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/space.hpp"

// The scene view's streamed world (manual 14, "Streamed worlds"): the client residency around the editor camera, the world
// document's objects always present, each open chunk document re-baked into the package the residency reads, the re-home.
namespace jage::editor {

// The ids of a subtree payload that `target` already holds, each mapped to one it does not; and the payload rewritten by such a map.
[[nodiscard]] std::map<scene::LocalId, scene::LocalId> fresh_subtree_ids(const scene::Document& target, const core::json::Value& payload);
void collect_subtree_ids(const core::json::Value& payload, std::vector<scene::LocalId>& out);  // the entity's id and those below it
void rewrite_subtree_ids(core::json::Value& payload, const std::map<scene::LocalId, scene::LocalId>& fresh);
// Every reference text of an entity: its components' and its prefab overrides', nested structs included.
void each_reference(const scene::Entity& e, const std::function<void(const std::string&)>& fn);

struct StreamedWorldOptions {
    std::int32_t activate_radius = 1, load_radius = 2;
    std::uint32_t commits_per_frame = 1;
    std::uint32_t lead_frames = 6;             // a wanted chunk activates no earlier than this many frames after its request
    std::uint64_t memory_budget = 0;           // 0: the client profile's
    std::int32_t proxy_radius = -1;            // the far ring in cells; -1: the client profile's (none without proxy packages)
    std::uint32_t kept = 16;                   // chunks with edits or open documents that stay loaded away from the camera
    [[nodiscard]] bool operator==(const StreamedWorldOptions&) const = default;
};

// Where the player starts as the stream sees it: the world document's StreamingSource, else its main or first camera; false without.
[[nodiscard]] bool world_start_view(const scene::Document& world, Camera& view);
// A line for each graph chunk or layer of the document's whose objects stand outside its box; for a world document all of its graph chunks.
struct BoxCheck {
    struct Part { std::string name; std::shared_ptr<const scene::Document> open; };  // open: null for one its files hold
    Part base;  // has the box
    std::vector<Part> units;
};
[[nodiscard]] std::vector<BoxCheck> boxes_of(Session& s, const OpenDocument& d);
[[nodiscard]] std::vector<std::string> outside_boxes(const scene::Project& project, const std::vector<BoxCheck>& boxes);  // on any thread

[[nodiscard]] Camera camera_in_grid(const ecs::World* world, Camera c);  // moved from Transform coordinates into the frame the chunk grid is laid out in

struct StreamedWorld {
    explicit StreamedWorld(Session& session) : s(session) {}
    ~StreamedWorld();
    StreamedWorld(const StreamedWorld&) = delete;
    StreamedWorld& operator=(const StreamedWorld&) = delete;

    // Fills `world` with the world document's objects and attaches the residency with the camera's source over what prepare_world made.
    // The terrain's and cells' GPU objects follow, a part of them each frame, before the first chunk is asked for.
    bool start(player::PreparedWorld&& prepared, ecs::World& world, renderer::Renderer& renderer, const StreamedWorldOptions& options, std::string& error);
    [[nodiscard]] bool opening() const noexcept { return prepared_ != nullptr; }
    void take_left_out(std::span<const streaming::LeftOut> left_out);
    // The first half of the end, without a wait: nothing of it draws and no further read, decode or derivation begins. Once `closed` is
    // true the destructor waits for nothing.
    void close();
    [[nodiscard]] bool closed() const;
    void take_databases(std::vector<std::shared_ptr<const void>>& out);  // of a closed one: any thread may free them
    // Before the frame records: open documents re-baked and refreshed, the source at the camera, the residency's update and commit.
    void frame(ecs::World& world);
    [[nodiscard]] bool terrain_material_changed() const;
    [[nodiscard]] bool edits_waiting() const;  // a document of the world holds an edit the next frame bakes
    // A grid chunk's package baked again from its open document, else its files, with its terrain files as they are.
    bool rebake_chunk(std::uint32_t unit, std::string& error);
    // The world's cells over its terrain, opened again after an edit of its table, with the chunks whose terrain is in.
    void open_cells();
    // The static colliders of chunks whose rows hold edits: built again on a job and taken here, for the queries of the systems that run while editing.
    void rebuild_ground(ecs::World& world);
    [[nodiscard]] bool ground_waits() const;  // built colliders the next frame takes

    // The project's components on the objects of the chunks that are in, which the packages leave out, for the systems that run while
    // editing: read on jobs from the documents and set on the rows here. `finish` waits for all of them, for a picture on request.
    void show_components(ecs::World& world, bool finish);
    void close_components();  // the reads of chunks end at their next object
    [[nodiscard]] bool components_closed() const;  // no read of a chunk runs any more
    [[nodiscard]] bool components_wait() const;  // the next frame sets more of them
    struct ComponentCounts { std::size_t objects = 0, made = 0; double read_ms = 0, place_ms = 0; };  // the longest read of a chunk, the longest share of a frame
    [[nodiscard]] ComponentCounts component_counts() const;
    void upload(const renderer::FrameTime& time);  // after the frame recorded
    // Until nothing is loading or binding around the camera, at most `seconds`; false when the time ran out.
    bool hold(ecs::World& world, double seconds);
    [[nodiscard]] bool looked_in(std::size_t look) const;  // the chunks around `looks[look]` are in with their assets
    static constexpr std::size_t kWindowLook = static_cast<std::size_t>(-1);
    void lacks(std::size_t look, ViewLacks& out) const;    // what a picture from there lacks; kWindowLook: from the window's camera
    [[nodiscard]] bool settled() const;  // the rings are in, their assets bound, their far-field sets and terrain tiles uploaded
    // The document and entity a drawn entity belongs to (`only`: of that document). `opening`: in a window a closed one is read beside the frame, named there: false.
    bool resolve(const ecs::World& world, std::uint64_t entity, std::string& document, scene::LocalId& id, std::string_view only = {}, std::string* opening = nullptr);
    // The drawn entities of a document's entities (the selection's outline).
    void drawn(ecs::World& world, const std::vector<std::uint64_t>& stables, std::vector<std::uint64_t>& out) const;
    [[nodiscard]] std::string unit_document(std::uint32_t unit) const;
    [[nodiscard]] std::uint32_t document_unit(std::string_view document) const;  // kNoChunk for the world document or another scene
    // After an edit of a chunk document: a root moved into another cell of its layer goes to that cell's document; returns `created`'s id.
    scene::LocalId edited(OpenDocument& d, const scene::Command& command, scene::LocalId created, bool follow_selection = true);

    // The way back to a chunk: the nearest one with objects, whether nothing stands around a camera, and that in words. Cameras but nothing_at's stand in the grid's frame.
    struct NearPart { std::uint32_t chunk = streaming::kNoChunk; double distance = 0; };
    [[nodiscard]] NearPart nearest_part(const Camera& c) const;
    [[nodiscard]] bool nothing_at(const ecs::World& world, const Camera& c) const;  // false while something is on its way
    [[nodiscard]] std::string nothing_text(const Camera& c, bool& way_back) const;
    void look_into(std::uint32_t chunk, Camera& c) const;  // the camera at the chunk's near side, looking at its middle
    // A graph chunk's box now and the one around its objects; `meets` names a chunk the new one would reach into.
    struct BoxFit { scene::ChunkBounds was, next; streaming::SpaceReach held; std::vector<std::string> by_position, left_out; std::uint32_t meets = streaming::kNoChunk; };
    // What a fit reads: the closed documents of its chunk, and the prefabs of all of them.
    struct FitRead {
        std::vector<std::string> names;
        std::vector<std::shared_ptr<const scene::Document>> open;
        std::map<std::string, scene::Document> closed;
        scene::PrefabCache prefabs;
        std::string error;
        void run(const std::shared_ptr<const platform::ResolvedRoot>& root);  // any thread
    };
    void fit_reads(std::uint32_t chunk, FitRead& out);
    [[nodiscard]] bool fit_box(std::uint32_t chunk, bool far, FitRead& read, BoxFit& out, std::string& error);
    [[nodiscard]] OpenDocument* box_document(std::uint32_t chunk, std::string& error);  // the one that holds the box, opened
    [[nodiscard]] std::span<const std::uint32_t> kept() const noexcept { return kept_; }

    Session& s;
    std::string name;
    scene::Project* project = nullptr;
    StreamedWorldOptions options;
    streaming::WorldIndex index;
    streaming::ResidencyProfile profile;
    std::unique_ptr<renderer::StreamedAssets> assets;
    player::WorldTerrain terrain;                       // the world's terrain, set up as the player's
    streaming::LiveCloudGround clouds_land;             // the same ground under the weather's clouds, built again after an edit
    std::unique_ptr<CellsView> cells;                   // the world's vegetation cells over that terrain, null without a table
    std::unique_ptr<assets::Database> cells_db;         // of the cells that went with the close
    std::map<std::uint32_t, std::pair<std::int32_t, std::int32_t>> grounds;  // per unit whose terrain the residency handed over, its chunk
    std::uint64_t material_revision = 0;
    scene::WorldTerrain terrain_block;                  // the world document's block and the index's grid: a re-bake codes its terrain on them
    scene::WorldGrid grid;
    std::vector<std::string> paths, proxy_paths;        // per unit, its packed client and proxy package; empty without one
    std::shared_ptr<streaming::PendingBakes> pending;   // the chunks the pack left to bake beside the frames; null when it left none
    renderer::Renderer* renderer_ = nullptr;
    std::int32_t proxy_radius = 0;                      // the far ring in use
    mutable std::mutex mutex;
    static inline std::atomic<void (*)(std::uint32_t unit)> bake_ends{nullptr};  // tests: on the job, before its end is seen
    void keep_package(std::uint32_t unit, std::vector<std::uint8_t> bytes);  // into rebaked, the one way there
    std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> rebaked;  // per unit, its open document's package
    std::unordered_map<std::uint32_t, std::string> spilled;                // per unit, the file its newest re-bake went to when it left saved
    // A unit's package as the reader takes it: the re-bake in memory, else its spilled file, else the packed one. Any thread.
    bool read_package(std::uint32_t unit, std::vector<std::uint8_t>& out, std::string& error) const;
    [[nodiscard]] std::string package_file(std::uint32_t unit) const;  // the file read while memory holds no re-bake of the unit; any thread
    [[nodiscard]] std::uint64_t rebaked_bytes() const;                 // what the re-baked packages and the kept statics hold in memory
    std::unordered_map<std::uint32_t, std::vector<std::uint64_t>> wanted;  // per unit in memory, the assets its package names, ascending
    std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> cell_streams;  // per grid unit read and not admitted, its cells deflated
    vegetation::WorldCells cells_files;                                    // what the reader reads them by; table_present false: none
    std::set<std::uint32_t> behind;                                        // units whose rows hold edits their package does not
    std::unordered_map<std::uint32_t, streaming::ClientStaticsCache> statics;  // per unit, its colliders and terrain as last baked
    struct SpillJob;
    struct Spill {
        ~Spill();  // waits for the write that runs, then the folder goes
        std::string dir;                // the process's own, made by the first spill and removed with the world
        std::shared_ptr<SpillJob> job;  // in a window one package at a time is written beside the frame
    } spill;
    std::unordered_map<std::uint32_t, std::uint64_t> spill_failed;  // per unit whose write failed, the tick of it: tried again 120 ticks later
    std::uint64_t spill_failures = 0;
    std::uint64_t spills = 0, documents_closed = 0;  // re-bakes written to files; picked chunk documents closed again
    player::ChunkStandIns stand_ins;                    // the world document's far objects that stand in for a chunk
    player::StreamArrivals arrivals;                    // what the reflection probes wait for
    streaming::Residency residency;                     // after what its I/O thread reads: it stops first
    std::map<std::string, std::uint64_t> shown;         // per open world document, the content revision the view shows
    struct GroundBuild;
    struct Grounds {
        Grounds();
        ~Grounds();
        [[nodiscard]] bool closed() const;  // no build runs: the end waits for none
        std::map<std::uint32_t, std::unique_ptr<GroundBuild>> building;
        std::map<std::uint32_t, std::uint64_t> made;                      // the document's revision a chunk's colliders were last built from
        std::map<std::uint32_t, std::vector<std::uint8_t>> statics;       // what they were baked to
        std::map<std::uint32_t, std::set<std::string>> said;              // what the last bake of a chunk left out, as reported
        std::uint64_t revision = 0;                                       // colliders replaced
    } ground;
    // Per unit, the mesh assets its colliders name and what they held when its package was baked: other content, and it bakes again.
    std::vector<std::vector<std::uint64_t>> collider_meshes;
    std::vector<core::Sha256> mesh_digests;
    ecs::Entity environment{};
    struct Own {
        Own();
        ~Own();
        struct State;
        std::unique_ptr<State> state;
    } project_rows;                                           // the project's components in the chunks
    std::vector<ecs::Entity> always;                    // the world document's objects
    std::unordered_map<std::uint64_t, scene::LocalId> always_owner;
    ecs::Entity source;                                 // the window's camera
    std::vector<Camera> looks;                          // where the pictures of clients are drawn from, as the view gave them for this frame
    std::vector<ecs::Entity> lookers;                   // their sources, then the one of the client whose call runs
    std::uint32_t replacing = 0;                        // changed assets on their way in, the ones before them drawn meanwhile
    std::uint64_t replaced = 0;
    std::uint64_t tick = 0, revision = 0, transitions = 0, rebakes = 0, value_edits = 0, rehomes = 0, assets_seen = 0, prefabs_seen = 0, prefabs_at_start = 0, types_seen = 0;
    std::unordered_map<std::uint32_t, std::uint64_t> unit_prefab_rev;
    std::unordered_map<std::uint32_t, std::set<std::string>> unit_prefab_deps;
    std::deque<std::pair<std::uint32_t, std::uint64_t>> pending_prefab_rebakes;
    std::string failed;                                 // why the open ended after `start`: the view closes the world
    std::unique_ptr<core::Work> work;                   // the open's progress row, until the rings around the camera are in first
    double pack_seconds = 0, hold_seconds = 0;
    std::uint32_t packed_baked = 0, packed_reused = 0;
    std::vector<std::string> warnings;

private:
    void open_step();  // the next part of the terrain and the cells
    void show_progress();
    std::unique_ptr<player::PreparedWorld> prepared_;  // what the open's steps still take
    bool place_always(ecs::World& world, std::string& error);
    void components_changed(std::uint32_t unit);  // its document changed in more than values
    void follow_components(ecs::World& world, std::uint32_t unit, const scene::Entity& e, const std::function<std::uint64_t(scene::LocalId)>& stable_of);
    [[nodiscard]] ecs::Entity make_row(ecs::World& world, std::uint32_t unit, std::size_t object);
    void place_row(ecs::World& world, std::uint32_t unit, std::size_t object, ecs::Entity row);
    bool rebake(const scene::Document& doc, const std::string& document, std::uint32_t unit, std::string& error);
    // The edits since `since` written into the entities the view already has; false when one needs the whole document made again.
    bool write_values(ecs::World& world, OpenDocument& d, std::uint64_t since);
    // A closed chunk read, checked against the prefabs that changed and baked on a job, on copies of what it needs.
    struct ClosedBake;
    // `since`: the prefab revision its package knows; `meshes`: whatever its prefabs did, for its collider meshes changed. On a job in the window.
    bool start_closed_bake(std::uint32_t unit, std::uint64_t since, const scene::Document* open, bool meshes, std::string& error);
    // After a change of the asset index: the units whose collider meshes hold something else bake again, one that is not in when it comes.
    void check_collider_meshes(ecs::World& world);
    void keep_meshes(std::uint32_t unit, std::span<const streaming::LeftOut> left_out);  // of the bake `statics` holds
    [[nodiscard]] bool baking() const;  // a bake or a look at the collider meshes runs or is due
    struct MeshCheck;
    std::shared_ptr<MeshCheck> mesh_check_;
    std::set<std::uint32_t> meshes_moved_;    // units to bake again for their collider meshes
    std::set<std::uint32_t> colliders_wait_;  // units whose last bake left out a collider an import brings
    bool meshes_due_ = false;                 // the asset index changed since the last check began
    [[nodiscard]] bool bake_running(std::uint32_t unit) const;
    std::unordered_map<std::uint32_t, std::uint64_t> package_writes_;  // per unit, how often `rebaked` got a package
    [[nodiscard]] bool open_bake_running(std::uint32_t unit) const;
    bool show_document(ecs::World& world, OpenDocument& d, std::uint32_t unit, bool refresh, std::string& error);
    std::set<std::uint32_t> bake_again_;  // units whose document has to bake once more after the running bake
    // What a pick opened and nothing holds closes; the re-bake of a saved chunk that left the rings goes to a file.
    void release_idle();
    std::set<std::uint32_t> picked_;  // units whose document a pick opened
    // The box of a graph chunk grows around what the command placed, moved or gave another shape, within its undo step.
    void grow_box(OpenDocument& d, std::uint32_t chunk, const scene::Command& command, scene::LocalId created);
    void follow_boxes(ecs::World& world);  // the index takes the boxes the open documents declare now
    void keep_edited();                    // the chunks the residency keeps for the editing
    [[nodiscard]] streaming::MeshBox mesh_box();
    [[nodiscard]] std::uint32_t box_meets(std::uint32_t chunk, const scene::ChunkBounds& box) const;  // another graph chunk it reaches into
    void part_box(std::uint32_t chunk, double lo[3], double hi[3]) const;
    [[nodiscard]] double part_distance(std::uint32_t chunk, const Camera& c) const;
    std::map<std::uint32_t, scene::ChunkBounds> boxes_refused_;
    std::vector<std::uint32_t> kept_;
    std::uint32_t written_ = streaming::kNoChunk;  // the unit whose document changed last
    bool over_kept_ = false;
    std::unordered_map<std::uint64_t, std::optional<std::pair<schema::Vec3, schema::Vec3>>> mesh_boxes_;  // of meshes the renderer does not hold
    std::uint64_t mesh_boxes_seen_ = 0;
    std::uint64_t idle_transitions_ = ~std::uint64_t{0}, idle_version_ = 0, idle_rebakes_ = 0, idle_tick_ = 0;
    std::uint64_t statics_baked_gone_ = 0, statics_reused_gone_ = 0;  // of the statics dropped with a spill
public:
    [[nodiscard]] std::uint64_t statics_baked() const;
    [[nodiscard]] std::uint64_t statics_reused() const;
private:
    void take_closed_bakes(ecs::World& world);
    std::vector<std::shared_ptr<ClosedBake>> closed_bakes_;
    std::shared_ptr<std::atomic<bool>> gone_ = std::make_shared<std::atomic<bool>>(false);  // the world closes: a queued job of it does nothing
    struct BakeProject;
    std::shared_ptr<BakeProject> bake_project_;  // the jobs', opened by the first after a change of the prefabs
    // The cover table read and derived on a job after an edit; the cells drawn until then are the old table's.
    struct CellsBake;
    void take_cells();
    std::shared_ptr<CellsBake> cells_bake_;
    bool cells_again_ = false;
    std::unique_ptr<scene::PrefabCache> prefabs_;  // what the instances of the running drag are made of
    std::uint64_t prefabs_tick_ = 0;
    bool rebake(OpenDocument& d, std::uint32_t unit, std::string& error);
    bool rebake_doc(std::string_view doc_name, const scene::Document& doc, std::uint32_t unit, std::string& error);
};

}  // namespace jage::editor
