#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/persist/chunk_states.hpp"
#include "jage/persist/client_content.hpp"
#include "jage/persist/journal.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/server_events.hpp"
#include "jage/persist/updater.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/scene/origin.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::physics { struct CharacterMotor; }
namespace jage::replication { class Session; }
namespace jage::scene { class Project; }
namespace jage::sim { struct Tick; }

namespace jage::persist {

struct WorldSource;
class Worker;

struct HostedWorldConfig {
    std::string world;                // a world document (streamed, manual 41) or a scene document (a world of one chunk, loaded at open)
    std::string content_base;         // the running content: a server build or the project folder
    std::string origin;               // where content patches come from
    std::string trusted_key;          // the manifest key; empty: the engine's trusted key
    std::string cache;                // the content cache's folder
    std::vector<std::string> warm;    // chunk keys held activated by a source each
    schema::Vec3 spawn{};             // the guest spawn: a source keeps its chunk activated
    std::string no_spawn;             // set: there is no guest spawn, and why
    streaming::StreamingSource source;
    streaming::ResidencyProfile streaming = streaming::ResidencyProfile::server();
    bool release_gate = true;
    double release_wait_seconds = 60, content_retry_seconds = 10, arrival_wait_seconds = 60;
};

struct HostedWorldCounters {
    std::uint64_t held_admissions = 0, stopped = 0;  // admissions that waited for the spawn chunk; body ticks held at a border
    std::uint64_t release_held = 0;                  // admissions that waited for their client to run the server's release
    std::uint64_t patches = 0;
    std::uint64_t adopt_failed = 0, adopt_scans = 0;  // marked chunk objects that could not be adopted; StableId scans run for non-empty adoption passes
};

// Opens the project a hosted server is given; the folder of a build is refused, and the error names its content folder.
[[nodiscard]] bool open_hosted_project(scene::Project& project, std::string_view folder, std::string& error);
// A motor held in place keeps no velocity and no ground that carries it on.
void stop_motor(physics::CharacterMotor& motor) noexcept;

// The world of a hosted server: its chunks around the players, their stored states, and the content release it runs (manual 33).
class HostedWorld {
public:
    // What the server around the world does for it, on the main thread but for post.
    struct Owner {
        // Any thread: runs `fn` on the main thread, in the server's step.
        virtual void post(std::function<void()> fn) = 0;
        virtual void refuse_login(ecs::Entity connection, std::uint64_t character, ZoneRefusalCode code, const std::string& why) = 0;
        // Writes an applied patch's batch with the owner's own keys; calls `done`, unless empty, exactly once, or no later patch is admitted.
        virtual void commit_patch(KvBatch& batch, std::function<void(bool ok, const std::string& error)> done) = 0;
        // Whether this server owns a chunk: a chunk of another is streamed but keeps no state here.
        [[nodiscard]] virtual bool mine(std::uint32_t) const { return true; }
        // The index is read and the chunks stream from here: what depends on its cells, before the first source.
        [[nodiscard]] virtual bool world_opened(const scene::Project&, HostedWorldConfig&, std::string&) { return true; }
        [[nodiscard]] virtual bool accepts(const streaming::WorldIndex&, std::string&) const { return true; }
        // Whether a body given to hold_ground is still out of play: its ground is let go in the first step that says no.
        [[nodiscard]] virtual bool out_of_play(ecs::Entity) const { return false; }
        virtual void before_swap() {}
        virtual void documents_swapped(std::span<const std::string>) {}
        virtual void index_changed() {}

    protected:
        ~Owner() = default;
    };
    using PatchEnd = std::function<void(bool ok, const core::json::Value& result, const std::string& error)>;
    enum class Pose : std::uint8_t { Ready, Waiting, Refused };

    // `label` is what answers and log lines call the server, "server <name>"; its first word stands alone in texts for players.
    HostedWorld(Owner& owner, HostedWorldCounters& counters, std::string label);
    ~HostedWorld();
    HostedWorld(const HostedWorld&) = delete;
    HostedWorld& operator=(const HostedWorld&) = delete;

    // Loads the world on the server's session; with a store its chunk states, its journal and the applied release are kept there.
    [[nodiscard]] bool open(replication::Session& session, HostedWorldConfig config, const scene::Project& project, KvStore* store, std::string& error);
    // Ends the patch thread. The owner calls it before it destroys this object, and runs nothing posted here after that.
    void stop();

    [[nodiscard]] LiveWorld* live() const noexcept JAGE_LIFETIMEBOUND { return live_.get(); }
    [[nodiscard]] Updater* updater() const noexcept JAGE_LIFETIMEBOUND { return updater_.get(); }
    [[nodiscard]] streaming::Residency* residency() const noexcept JAGE_LIFETIMEBOUND { return residency_.get(); }
    [[nodiscard]] const streaming::WorldIndex* index() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const ChunkStates& states() const noexcept JAGE_LIFETIMEBOUND { return states_; }
    [[nodiscard]] std::string chunk_name(std::uint32_t c) const;  // needs a streamed world
    [[nodiscard]] std::uint32_t chunk_of(std::string_view name) const;
    [[nodiscard]] std::uint32_t chunk_at(const schema::Vec3d& p) const;  // of a place in the world's coordinates; needs a streamed world

    // The step: begin_step, what was posted, take_client_releases, retry_content; then the systems and logins (manual 33, "Streamed worlds").
    void begin_step(std::uint64_t step) noexcept;
    void stream(const sim::Tick& tick);
    void commit_stream(const sim::Tick& tick);
    void border();
    // Adopts every ZoneChunkObject not yet tracked by ChunkStates in one pass (per-step calls skip already-reported failures).
    void adopt_marked(std::uint32_t only_chunk = streaming::kNoChunk, bool retry_failed = true);
    // The changed chunk states since the last call and those of the loaded chunks.
    void write_states(KvBatch& batch);
    // The same for a commit that may fail; `stored` is the last capture a commit stored, 0 for none. Returns this capture's number.
    [[nodiscard]] std::uint64_t capture_states(KvBatch& batch, std::uint64_t stored);
    [[nodiscard]] bool set_layer(std::string_view layer, std::string_view state, std::string& error);

    // A login waits for the ground: the guest spawn's chunk, or the chunk of a pose, which gets a source until the wait ends.
    [[nodiscard]] bool spawn_waits() const;
    [[nodiscard]] bool spawn_failed() const;  // needs a streamed world
    // A second pose of a connection replaces its first.
    [[nodiscard]] Pose hold_pose(ecs::Entity connection, const schema::Vec3d& pose, std::string& why);
    [[nodiscard]] Pose pose_state(ecs::Entity connection, double now, std::string& why) const;
    void drop_pose(ecs::Entity connection);
    // A disabled body streams nothing: its ground stays for it while the owner answers out_of_play.
    void hold_ground(ecs::Entity body);

    // Content patches. patch blocks its caller; start_patch answers `end` on the main thread once the patch is durable.
    [[nodiscard]] bool patch_origin(std::string_view origin, std::string& from, std::string& error) const;
    [[nodiscard]] bool patch(std::string_view origin, core::json::Value& result, std::string& error);
    void start_patch(const std::string& from, PatchEnd end);
    [[nodiscard]] bool patching() const noexcept { return patch_in_flight_; }
    [[nodiscard]] const std::string& label() const noexcept JAGE_LIFETIMEBOUND { return label_; }
    // The applied release's packages are damaged or missing: nobody enters until they are fetched again.
    [[nodiscard]] bool content_missing() const noexcept { return content_missing_; }
    [[nodiscard]] bool content_lost() const noexcept { return content_lost_.load(); }  // any thread: content_missing at the step's start
    [[nodiscard]] std::string missing_told() const { return "the " + kind_ + " is missing part of its content and fetches it again"; }
    [[nodiscard]] const std::string& content_error() const noexcept JAGE_LIFETIMEBOUND { return content_error_; }
    [[nodiscard]] std::uint64_t content_retries() const noexcept { return content_retries_; }
    [[nodiscard]] const ResumeReport& resumed() const noexcept JAGE_LIFETIMEBOUND { return resumed_; }
    void retry_content();

    // The release the server runs, announced to its clients; behind the gate a login waits until its client runs it.
    [[nodiscard]] const ContentRelease& release() const noexcept JAGE_LIFETIMEBOUND { return release_; }
    [[nodiscard]] std::string release_world() const;
    [[nodiscard]] bool announces() const noexcept { return announces_; }
    [[nodiscard]] bool gated() const noexcept { return release_gate_; }
    [[nodiscard]] bool runs_release(ecs::Entity connection) const;
    void announce(ecs::Entity connection);
    void take_client_releases();
    void hold_release(ecs::Entity connection, const replication::NetAdmission& admission, double now);
    void drop_release_waits(const std::function<bool(ecs::Entity, const replication::NetAdmission&)>& drop);

private:
    struct PatchRun;
    using RunEnd = std::function<void(bool ok, PatchRun& run)>;
    struct PoseWait {
        ecs::Entity connection, source;
        std::uint32_t chunk = streaming::kNoChunk;
        double since = 0;
    };
    struct HeldGround {
        ecs::Entity body, source;
        std::uint64_t since = 0;  // the first step without the body's own source
        bool ending = false;
    };
    struct ReleaseWait {
        ecs::Entity connection;
        replication::NetAdmission admission;
        double since = 0, next_announce = 0;
    };
    static void hook_activated(void* context, ecs::World& w, std::uint32_t chunk, std::uint64_t);
    static void hook_deactivating(void* context, ecs::World& w, std::uint32_t chunk, std::uint64_t);
    static bool fetch_missing(Updater& u, const std::string& from, std::uint64_t at_least, UpdatePlan& plan, ResumeReport& report, std::string& why);
    [[nodiscard]] const scene::GridFrame& grid_frame() const JAGE_LIFETIMEBOUND;  // as the world's origin stands now
    void add_source(ecs::Entity e);
    void tell_ground();
    void step_grounds(std::uint64_t step);
    [[nodiscard]] ecs::Entity placed_at(const schema::Vec3d& at);  // a new entity there, `at` in the world's coordinates
    ecs::Entity fixed_source(const schema::Vec3d& at, std::int32_t activate, std::int32_t load);  // `at` in the world's coordinates
    void resume_release();
    void step_release_wait();
    [[nodiscard]] bool attach_world(const scene::Project& project, std::string& error);
    void run_patch(std::function<bool(UpdatePlan&, std::string&)> fetch, RunEnd end);
    [[nodiscard]] bool read_next_index(PatchRun& run);
    [[nodiscard]] bool admit_patch(PatchRun& run);
    [[nodiscard]] bool open_next_source(PatchRun& run);
    [[nodiscard]] bool finish_patch(PatchRun& run, std::function<void(bool ok, const std::string& error)> durable);
    void refresh_release();
    void lose_content(const std::string& why);

    Owner& owner_;
    HostedWorldCounters& counters_;
    const std::string label_, kind_;
    replication::Session* session_ = nullptr;
    ecs::World* world_ = nullptr;
    KvStore* store_ = nullptr;  // null: nothing is kept
    HostedWorldConfig config_;
    std::unique_ptr<LiveWorld> live_;
    // destroyed in reverse: the residency joins its read thread, which reads from the source and the updater's cache
    std::unique_ptr<Updater> updater_;
    std::unique_ptr<WorldSource> source_;
    std::unique_ptr<streaming::Residency> residency_;
    ChunkStates states_;
    mutable scene::GridFrame grid_frame_;
    std::vector<std::uint64_t> captured_sequence_;          // per chunk: its journal's sequence at its last capture
    std::unordered_map<std::uint64_t, schema::Vec3d> good_;  // a body's last place in an activated chunk, in the world's coordinates
    std::vector<PoseWait> poses_;
    std::vector<HeldGround> grounds_;
    std::uint32_t spawn_chunk_ = streaming::kNoChunk;
    std::vector<std::uint32_t> kept_chunks_;  // the guest spawn's and the warm ones
    std::uint64_t told_world_ = 0;            // the World whose streamed world was told
    bool told_ground_ = false;
    std::uint32_t source_tick_ = 0;
    std::uint64_t step_ = 0;
    std::unique_ptr<ecs::Query> new_bodies_q_, sources_q_, border_q_, chunk_objects_q_, stable_q_;
    std::unordered_map<std::uint64_t, std::string> adopt_failed_reported_;  // entity id -> last reported failure reason
    std::unique_ptr<Worker> fetcher_;  // content patches, apart from the owner's writes
    bool patch_in_flight_ = false;
    bool content_missing_ = false;
    std::atomic<bool> content_lost_{false};
    std::string content_error_;
    double next_content_retry_ = 0;
    std::uint64_t content_retries_ = 0;
    ResumeReport resumed_;
    bool release_gate_ = false, announces_ = false;  // the gate; announcements (a streamed world over a build)
    ContentRelease release_{};
    std::vector<ReleaseWait> release_wait_;
    std::unordered_map<std::uint64_t, ContentRelease> client_release_;  // by connection entity id: the release it says it runs
};

}  // namespace jage::persist

JAGE_FP_STRICT_END
