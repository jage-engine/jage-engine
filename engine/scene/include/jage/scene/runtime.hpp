#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/project.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scene {

// Scene flow of a play world: additive loads, per-scene entity ownership, one active scene, a persistent scope; main thread only.

struct SceneHandle {
    std::uint32_t id = 0;
    [[nodiscard]] constexpr bool valid() const noexcept { return id != 0; }
    [[nodiscard]] constexpr bool operator==(const SceneHandle&) const noexcept = default;
};

// Ready: prepared and held for its activation; Unloading: out of play, its entities going.
enum class SceneState : std::uint8_t { Loading, Loaded, Failed, Ready, Unloading };
enum class LoadMode : std::uint8_t { Additive, Single };  // Single unloads every other non-persistent scene once the new one is in

// What a load cost, stage after stage, in wall time. The stages up to `prepare_ns` run on the preparing job of load_async.
struct SceneLoadTimes {
    FolderReadTimes text;         // the scene's own files
    std::uint64_t entities = 0;
    std::int64_t expand_ns = 0;   // the prefabs' objects
    std::int64_t prepare_ns = 0;  // the files beside the scene, the asset ids, what the owner reads ahead
    std::int64_t bind_ns = 0;     // set_before_instantiate: the assets
    std::int64_t enter_ns = 0;    // the scene listeners
    std::int64_t create_ns = 0;   // the entities and their components
    std::int64_t close_ns = 0;    // the files bound to the entities, the document freed
};

[[nodiscard]] core::json::Value load_times_json(std::string_view scene, const SceneLoadTimes& times);  // milliseconds, a member of the start report
[[nodiscard]] std::string load_times_text(const SceneLoadTimes& times);  // one line, the same figures

struct LoadedScene {
    SceneHandle handle;
    std::string name;                   // the project registry name; "persistent" for the persistent scope
    SceneState state = SceneState::Loading;
    bool persistent = false;
    std::vector<ecs::Entity> entities;  // the ledger: document tree order, then adopted entities
    std::unordered_map<std::uint64_t, std::string> names;  // the document's name of each entity it created, by entity id
    std::vector<Issue> issues;
    std::vector<std::string> prefabs;   // the prefab documents its load expanded
    std::vector<std::uint64_t> assets;  // every asset id its expanded documents name, sorted
    std::size_t unload_total = 0;       // the ledger's size when an asynchronous unload began
    std::unordered_set<std::uint64_t> unload_disabled;  // the entities that unload disabled
    float progress = 0;                 // a deterministic flow's progress at the last frame
    SceneLoadTimes times;               // of the last document that came in
};

enum class SceneEventKind : std::uint8_t { Loaded, Unloaded, ActiveChanged };

// ActiveChanged goes from `previous` to `scene`; 0 is none.
struct SceneEvent {
    SceneEventKind kind = SceneEventKind::Loaded;
    SceneHandle scene;
    SceneHandle previous;
    LoadMode mode = LoadMode::Additive;
};

// A scene whose entities the host made itself, as an editor fills the world of a play, each with `owner` as its SceneOwner.
struct MadeScene {
    std::string name;
    std::uint32_t owner = 0;            // SceneManager::kPersistentId or kFirstId
    Instantiated made;
    std::vector<Issue> issues;
    std::vector<std::string> prefabs;   // the prefab documents its expansion took
    std::vector<std::uint64_t> assets;  // document_asset_ids of the expanded document
};

namespace detail {
// The host replaces the snapshot between calls. A load pins the one it began with.
struct ProjectSource {
    std::shared_ptr<Project> current;
};
}  // namespace detail

class SceneManager {
public:
    SceneManager(ecs::World& world, Project project);
    SceneManager(ecs::World& world, std::shared_ptr<detail::ProjectSource> source);
    ~SceneManager();  // waits for the loads in flight, leaves the world's entities alone
    SceneManager(const SceneManager&) = delete;
    SceneManager& operator=(const SceneManager&) = delete;

    // Persistent documents into the persistent scope, then the boot documents; the first boot scene becomes active.
    [[nodiscard]] bool boot(std::vector<Issue>& issues);

    static constexpr std::uint32_t kPersistentId = 1, kFirstId = 2;  // the persistent scope, and the first scene of a flow
    // Takes over what the host made, as if a load had brought it: false for a second first scene and a persistent one that is in.
    bool enter(MadeScene scene);
    // Asked on the frame thread as a load begins: a document to take instead of the files, null for none.
    void set_open_documents(std::function<std::shared_ptr<const Document>(std::string_view name)> open) { open_documents_ = std::move(open); }

    // Synchronous load; an invalid handle with the reason in `issues` when the document is unknown or does not open.
    [[nodiscard]] SceneHandle load(std::string_view name, LoadMode mode, std::vector<Issue>& issues);
    // Prepared on the job workers, instantiated by `sync`; `activate` false holds it as Ready, the later loads behind it.
    [[nodiscard]] SceneHandle load_async(std::string_view name, LoadMode mode = LoadMode::Additive, bool activate = true);
    // Sorted direct asset ids of the expanded document, empty before preparation or after a failure or unload.
    [[nodiscard]] std::span<const std::uint64_t> load_assets(SceneHandle handle) const noexcept JAGE_LIFETIMEBOUND;
    // A held load enters at the next sync. Each later load warns once after waiting five seconds. Returns false if no load is pending.
    bool allow_activation(SceneHandle handle, bool allow = true);
    // Instantiates finished loads in request order (the order a synchronous run would use); returns how many completed.
    std::size_t sync(std::size_t max_scenes = (std::numeric_limits<std::size_t>::max)());
    void wait(SceneHandle handle);  // helps the job system until that load and the earlier ones are in or held
    void wait_all();
    [[nodiscard]] std::size_t pending() const noexcept { return queue_.size(); }
    // Once a frame: the finished loads in, the unloads' budget, a due release.
    void frame();
    // Between frames: sync, except in a deterministic flow.
    void poll();
    // Deterministic: `frame` waits for every load before it, so scenes change by frame, never by worker speed.
    void set_deterministic(bool on) noexcept { deterministic_ = on; }
    [[nodiscard]] bool deterministic() const noexcept { return deterministic_; }
    // A load: preparation to 0.9, Ready 0.9, Loaded 1; an unload: entities destroyed; else 1 (manual 11).
    [[nodiscard]] float progress(SceneHandle handle) const noexcept;
    static constexpr float kPreparedProgress = 0.9f;

    // Destroys exactly the entities the scene owns; a load not in yet ends as Failed, a Failed scene is dropped.
    bool unload(SceneHandle handle);
    // Out of play now, its entities destroyed by `frame` at `unload_budget` a frame.
    bool unload_async(SceneHandle handle);
    void set_unload_budget(std::size_t entities_per_frame) noexcept { unload_budget_ = entities_per_frame == 0 ? 1 : entities_per_frame; }
    [[nodiscard]] std::size_t unload_budget() const noexcept { return unload_budget_; }
    // Drops the cached prefab documents no scene expanded, then runs the after-release hook (the renderer's and physics'
    // unused assets); while a preparation runs, 0 and the next frame does it.
    std::size_t release_unused();
    // The renderer's and physics' share of a release (manual 11, "Releasing assets"): the asset ids it may free, then the count
    // that frees what it left unused. The release that ends an unload_async counts the world over frames at the release budget.
    struct ReleaseHooks {
        std::function<std::vector<std::uint64_t>()> candidates;
        std::function<void(AssetUsers&)> finish;
        std::function<void(const std::set<std::string, std::less<>>&)> trim_templates;
    };
    void set_release_hooks(ReleaseHooks hooks) { release_hooks_ = std::move(hooks); }
    void set_release_budget(std::size_t rows_per_frame) noexcept { release_budget_ = rows_per_frame == 0 ? 1 : rows_per_frame; }
    [[nodiscard]] std::size_t release_budget() const noexcept { return release_budget_; }
    [[nodiscard]] bool release_counting() const noexcept { return counting_ != nullptr; }
    [[nodiscard]] std::uint64_t release_rows_last_frame() const noexcept { return release_rows_frame_; }
    // The users of the candidate assets: the world's entities, the loaded scenes' and prepared loads' documents, a user per
    // loaded scene of its scene_asset_id, and the cached prefab documents.
    void count_asset_users(AssetUsers& users) const;
    void count_document_users(AssetUsers& users) const;  // the same without the world
    // The prefab documents the last release dropped from the cache, by path.
    [[nodiscard]] const std::vector<std::string>& released_prefabs() const noexcept { return last_released_; }
    [[nodiscard]] std::size_t released_documents() const noexcept { return released_; }
    bool set_active(SceneHandle handle);  // a loaded, non-persistent scene
    [[nodiscard]] SceneHandle active() const noexcept { return SceneHandle{active_}; }
    [[nodiscard]] SceneHandle persistent() const noexcept { return SceneHandle{kPersistentId}; }

    [[nodiscard]] SceneHandle find(std::string_view name) const noexcept;
    // Also for the last 256 unloaded scenes; empty for unknown handles.
    [[nodiscard]] std::string_view scene_name(SceneHandle handle) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const LoadedScene* scene(SceneHandle handle) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::vector<SceneHandle> scenes() const;  // the persistent scope first, then load order
    [[nodiscard]] SceneHandle owner_of(ecs::Entity entity) const noexcept;
    // The name the entity's scene document gave it; empty for runtime entities and unknown ones.
    [[nodiscard]] std::string_view name_of(ecs::Entity entity) const noexcept JAGE_LIFETIMEBOUND;
    // Gives a runtime entity to a scene (or to the persistent scope), leaving the scene that owned it.
    bool adopt(ecs::Entity entity, SceneHandle handle);
    // The entity and every entity below it into the persistent scope.
    bool keep_across_loads(ecs::Entity entity);
    // The events since the last call, in order; the oldest go past 1024.
    [[nodiscard]] std::vector<SceneEvent> take_events();
    // Drops the cached prefab documents, so the next load reads them again (a content patch swapped their files).
    void forget_prefabs();
    // Called with each loaded document, prefabs expanded, right before its entities are made: what they need bound binds here.
    void set_before_instantiate(std::function<void(const Document& expanded)> hook) {
        set_before_instantiate(hook ? [h = std::move(hook)](std::string_view, const Document& expanded, const std::shared_ptr<void>&) { h(expanded); } : BeforeInstantiate{});
    }
    // `content` is what the content reader gave for this load, null for a synchronous one.
    using BeforeInstantiate = std::function<void(std::string_view name, const Document& expanded, const std::shared_ptr<void>& content)>;
    void set_before_instantiate(BeforeInstantiate hook) {
        before_instantiate_ = hook ? [h = std::move(hook)](Project&, std::string_view name, const Document& doc, const std::shared_ptr<void>& content) { h(name, doc, content); } : BindDocument{};
    }
    void set_before_instantiate(std::function<void(Project&, std::string_view, const Document&, const std::shared_ptr<void>&)> hook) {
        before_instantiate_ = std::move(hook);
    }
    // Asked on the frame thread as a load_async begins; what it returns runs in the preparing job and reads the document's files.
    using ContentReader = std::function<std::shared_ptr<void>(const Document& expanded)>;
    // A real-time load polls the reader's result on the frame thread until it can enter the world.
    using ContentReady = std::function<bool(const std::shared_ptr<void>&, std::string& error)>;
    void set_content_reader(std::function<ContentReader()> make, ContentReady ready = {}) {
        read_content_ = std::move(make);
        content_ready_ = std::move(ready);
    }

    [[nodiscard]] const Project& project() const noexcept JAGE_LIFETIMEBOUND { return *source_->current; }
    [[nodiscard]] ecs::World& world() noexcept { return world_; }

private:
    struct Pending;
    struct Cache;
    Pending* begin(std::string_view name, LoadMode mode, SceneHandle& handle) JAGE_LIFETIMEBOUND;
    void finish(Pending& pending);
    static void hold(LoadedScene& rec, Instantiated made, std::vector<Issue>& issues, std::vector<std::string>& prefabs, std::vector<std::uint64_t>& assets);
    void destroy_entities(LoadedScene& rec, std::size_t budget = (std::numeric_limits<std::size_t>::max)());
    LoadedScene* record(std::uint32_t id) noexcept JAGE_LIFETIMEBOUND;
    void drop(std::uint32_t id);
    void gone(LoadedScene& rec);
    void make_active(std::uint32_t id);
    void hand_over_active(std::uint32_t leaving);
    void emit(SceneEvent event);
    [[nodiscard]] float live_progress(const LoadedScene& rec) const noexcept;

    ecs::World& world_;
    std::shared_ptr<detail::ProjectSource> source_;
    std::unique_ptr<Cache> cache_;
    std::vector<std::unique_ptr<LoadedScene>> scenes_;
    std::deque<std::unique_ptr<Pending>> queue_;
    std::vector<std::string> persistent_documents_;
    std::function<std::shared_ptr<const Document>(std::string_view)> open_documents_;
    std::uint32_t next_id_ = kFirstId;
    std::uint32_t active_ = 0;
    std::size_t sync_ready(std::size_t max_scenes, bool blocking);
    ContentReady content_ready_;
    using BindDocument = std::function<void(Project&, std::string_view, const Document&, const std::shared_ptr<void>&)>;
    BindDocument before_instantiate_;
    std::function<ContentReader()> read_content_;
    struct Counting;
    std::size_t drop_unused_prefabs();
    void step_release();
    ReleaseHooks release_hooks_;
    std::unique_ptr<Counting> counting_;
    std::size_t release_budget_ = 16384;
    std::uint64_t release_rows_frame_ = 0;
    std::vector<std::string> last_released_;
    std::deque<SceneEvent> events_;
    std::map<std::uint32_t, std::string> gone_names_;  // the last 256
    std::size_t unload_budget_ = 1024;
    std::size_t released_ = 0;
    bool release_due_ = false;
    bool deterministic_ = false;
};

// The root of the project whose documents the world shows, its newest SceneManager's; null without one. Any thread.
[[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> project_root_of(const ecs::World& world);

// Destroys up to `budget` entities from the back of `entities` that `owner` still owns, detaching a parent or child another owner
// holds first; the unload of a scene and of a streamed chunk. Returns how many it took off the list.
std::size_t destroy_owned(ecs::World& world, std::uint32_t owner, std::vector<ecs::Entity>& entities, std::size_t budget);

// Name of `scene_id` from the SceneManager attached to `world`, or empty when none.
[[nodiscard]] std::string scene_name_of_world(const ecs::World& world, std::uint32_t scene_id);

// A `jage scene` subcommand of another module (the scripting services' release-unused): called with the arguments after its name.
using SceneSubcommand = int (*)(std::span<const std::string_view> args);
bool add_scene_subcommand(std::string_view name, SceneSubcommand command);

}  // namespace jage::scene

JAGE_FP_STRICT_END
