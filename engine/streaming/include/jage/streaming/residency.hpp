#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/proxy_package.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Residency of a streamed world (manual 41, "Residency"): sources, the per-chunk state machine, rings with
// hysteresis and linger, the deterministic queue, the I/O thread jage-stream-io, decode jobs, commit and unload budgets.
namespace jage::streaming {

enum class SourceTarget : std::uint8_t { Loaded = 0, Activated = 1 };

// The most entries a promotion log holds, on the server and on every client following it.
inline constexpr std::size_t kMaxStaticPromotions = std::size_t{1} << 20;

// A position the world streams around: a player body, the guest spawn, a warm border entity, a camera. Radii in cells (Chebyshev).
// Whether a client holds its simulation while the chunk under the source is late (manual 41, "Ground holds").
enum class SourceGround : std::uint8_t {
    Body = 0,    // when the source's entity or a parent of it is a character or a dynamic rigid body
    Always = 1,
    Never = 2,
};
struct StreamingSource {
    std::int32_t activate_radius = 1;
    std::int32_t load_radius = 2;
    std::int32_t priority = 0;
    SourceTarget target = SourceTarget::Activated;
    float linger_s = 60;
    SourceGround ground = SourceGround::Body;
};

// A far object of the always-loaded world that stands in for a chunk: it and its children draw only while the chunk's rows do not.
struct ChunkStandIn {
    schema::StringId chunk;
};

void link_streaming_components() noexcept;  // keeps the registration in static-library links

// A runtime layer's state, set by the server (manual 41, "Runtime layers"); a layer is never more active than its parent.
enum class LayerState : std::uint8_t { Unloaded = 0, Loaded = 1, Activated = 2 };
[[nodiscard]] std::string_view layer_state_name(LayerState state) noexcept;

enum class ChunkState : std::uint8_t { Unloaded = 0, Loading = 1, Loaded = 2, Activated = 3, Deactivating = 4, Failed = 5 };
[[nodiscard]] std::string_view state_name(ChunkState state) noexcept;

// What the sequence hash records, each at a tick that the source positions alone decide.
enum class Transition : std::uint8_t { Load = 1, Request = 2, Activate = 3, Linger = 4, Hold = 5, Deactivate = 6, Deactivated = 7, Unload = 8, Cancel = 9, Fail = 10, Swap = 11, ProxyLoad = 12, ProxyUnload = 13 };
[[nodiscard]] std::string_view transition_name(Transition transition) noexcept;
struct TransitionRecord {
    std::uint64_t tick = 0;
    std::uint32_t chunk = 0;
    Transition transition = Transition::Load;
};

// A chunk due at its tick and not ready (manual 41, "Late chunks"): the tick waits for it, or it stays pending and activates in the first
// later tick that finds it ready. Nothing in Pend waits, so it runs on a thread that draws.
enum class LatePolicy : std::uint8_t { Wait = 0, Pend = 1 };

// Profile values; the server's copy the measured behaviour of a large-world game's server.
struct ResidencyProfile {
    std::uint32_t lead_ticks = 30;             // L: a chunk activates no earlier than L ticks after its request
    std::int32_t margin = 1;                   // cells beyond a radius before a chunk is let go
    double tick_hz = 30;                       // turns linger_s into ticks
    std::uint32_t commits_per_tick = 1;
    std::uint32_t destroys_per_tick = 1024;    // the deactivating chunk's entity destroys a tick
    std::uint32_t unloads_per_tick = 4;
    std::uint32_t reads_in_flight = 4;         // reads handed to the I/O thread and not yet back
    std::uint64_t read_bytes_in_flight = std::uint64_t{64} << 20;
    std::uint64_t memory_budget = std::uint64_t{3} << 29;  // chunk data, charged by each package's stored bytes in the index and an eighth
    std::uint32_t layer_groups = 4;            // physics' block ids reserved per chunk
    LatePolicy late = LatePolicy::Wait;        // server() waits: its tick is its clock; client() pends
    PackageTarget target = PackageTarget::Server;  // the packages it reads: a server's rows and static blocks, a client's render rows
    std::int32_t proxy_radius = 0;                 // client: the far ring, cells from a source's cell to a chunk's own cell whose proxies load; 0 none
    std::size_t promotion_limit = kMaxStaticPromotions;  // promote() refuses a new entry once the log holds this many (at most the constant)
    [[nodiscard]] static ResidencyProfile server() noexcept;
    [[nodiscard]] static ResidencyProfile client() noexcept;
};

// The client's asset side (the renderer's streamed assets), one call per chunk transition and one `ready` a frame per chunk whose assets
// are in flight: a chunk is Loaded, and so may activate, only once every asset its package names is bound.
struct ChunkAssets {
    void (*want)(void* context, std::uint32_t chunk, std::span<const std::uint64_t> assets) = nullptr;  // its package decoded
    bool (*ready)(void* context, std::uint32_t chunk) = nullptr;                                       // every asset bound
    void (*hurry)(void* context, std::uint32_t chunk) = nullptr;   // LatePolicy::Wait: binds the rest now, on the calling thread
    // release for an activated chunk whose old rows still draw: its old assets move to chunk + unit count until the swap ends (null: release)
    void (*renew)(void* context, std::uint32_t chunk) = nullptr;
    void (*prefer)(void* context, std::uint32_t chunk) = nullptr;  // LatePolicy::Pend: it is due, its reads go first; returns at once
    void (*release)(void* context, std::uint32_t chunk) = nullptr; // unloaded or failed: its references dropped
    // A chunk's terrain (section 6), once per load just before `want` and only with terrain; the view stays valid until its `release`.
    void (*terrain)(void* context, std::uint32_t chunk, const ClientTerrain& view) = nullptr;
    // Its vegetation cells (section 7), right after `terrain` and only with cells; the view stays valid until its `release`.
    void (*vegetation)(void* context, std::uint32_t chunk, const ClientVegetation& view) = nullptr;
    // The far ring: a proxy package read and its container checked (the asset side takes the bytes), bound yet, bound now, dropped.
    void (*proxies)(void* context, std::uint32_t chunk, std::vector<std::uint8_t>& package, const ProxyPackage& view) = nullptr;
    bool (*proxies_ready)(void* context, std::uint32_t chunk) = nullptr;
    void (*hurry_proxies)(void* context, std::uint32_t chunk) = nullptr;
    void (*drop_proxies)(void* context, std::uint32_t chunk) = nullptr;
    // The chunk's sources draw (Activate: its rows entered this tick) or its proxy does (Deactivate: its rows left the picture this tick).
    void (*sources_drawn)(void* context, std::uint32_t chunk, bool drawn) = nullptr;
    void* context = nullptr;
    void (*want_members)(void*, std::uint32_t, std::span<const std::uint64_t>, std::span<const ClientMember>) = nullptr;
};

// The grid chunk whose terrain and cells a released unit held; kNoChunk for a layer's unit and the old half of a swapped one.
[[nodiscard]] constexpr std::uint32_t ground_chunk(std::uint32_t unit, std::uint32_t chunk_count) noexcept { return unit < chunk_count ? unit : kNoChunk; }

// The verified plain bytes of a chunk's package, called on the I/O thread: the build's Content in a game, memory in tests.
struct PackageReader {
    bool (*read)(void* context, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) = nullptr;
    bool (*read_proxy)(void* context, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) = nullptr;  // the far ring's
    void* context = nullptr;
    bool exact_lengths = false;  // what it reads is as long as the index's stored length (no pack compression or encryption)
};

enum class Health : std::uint8_t { Ok = 0, Degraded = 1 };

// What a zone does at a chunk's transitions (manual 41, "Hooks, adoption, promotion, swaps"), on the frame thread at ticks the sources
// decide: `activated` after its package's commit (rows in baked order, adopted ones after them), `deactivating` before its first destroy.
struct ChunkHooks {
    void (*activated)(void* context, ecs::World& world, std::uint32_t chunk, std::uint64_t tick) = nullptr;
    void (*deactivating)(void* context, ecs::World& world, std::uint32_t chunk, std::uint64_t tick) = nullptr;
    void* context = nullptr;
};

class Residency;
struct StaticPromotion { std::uint32_t chunk; std::uint64_t stable; };
// On the world's frame thread, between attach and destruction.
[[nodiscard]] Residency* residency_of(const ecs::World& world) noexcept;
// A caller's cached answer, looked up again only after a residency attached or ended anywhere.
struct ResidencyLookup {
    std::uint64_t generation = 0;
    std::uint64_t world = 0;
    Residency* residency = nullptr;
};
[[nodiscard]] Residency* residency_of(const ecs::World& world, ResidencyLookup& cache) noexcept;

// A library's view of every residency's transitions (manual 41, "Chunk listeners"): called after the zone's hooks, on the frame thread,
// at the same points. Registered at static initialisation; the list lives as long as the process.
struct ChunkListener {
    void (*activated)(Residency& residency, ecs::World& world, std::uint32_t chunk, std::uint64_t tick) = nullptr;
    void (*deactivating)(Residency& residency, ecs::World& world, std::uint32_t chunk, std::uint64_t tick) = nullptr;
    // A residency ends or leaves the world, its packages still alive: a listener drops what points into them.
    void (*ended)(Residency& residency, ecs::World& world) = nullptr;
};
void add_chunk_listener(ChunkListener listener) noexcept;

// A stream-late activation: what it lacked at its tick, and how long until it activated (wall clock). Under LatePolicy::Wait the tick
// waited for it and no transition changed.
enum class LateStage : std::uint8_t { Unread = 0, Reading = 1, Decoding = 2 };
[[nodiscard]] std::string_view late_stage_name(LateStage stage) noexcept;
struct LateRecord {
    std::uint64_t tick = 0;
    std::uint32_t chunk = 0;
    LateStage stage = LateStage::Unread;
    std::int64_t waited_ns = 0;
};

struct ResidencyCounters {
    std::uint64_t transitions = 0, loads = 0, requests = 0, activations = 0, deactivations = 0, unloads = 0, failures = 0;
    std::uint64_t late = 0;                    // stream-late: activations whose bytes were not ready at their tick
    std::uint64_t reads = 0, read_bytes = 0, recomputes = 0, destroyed = 0;
    std::uint64_t resident_bytes = 0, resident_peak = 0;  // package bytes and block shapes in memory, reads included
    std::uint64_t charged = 0, charged_peak = 0;          // the budget's view: stored bytes of every chunk loading or resident
    std::uint32_t swaps_pending = 0;           // refreshed chunks whose old rows draw until the new ones are ready, at the last commit
    std::uint32_t pending = 0;                 // LatePolicy::Pend: chunks due at the last commit and not ready then
    std::uint32_t loading = 0, loaded = 0, activated = 0, failed = 0;
    std::int64_t wanted_ns = 0, wanted_max_ns = 0;        // thread CPU of the wanted set's recomputes (the walks included), sum and max
    std::uint64_t layer_changes = 0;                      // set_layer_state calls that changed a layer
    // the far ring: proxy packages loaded and unloaded, read, held here until handed over, handed, late at a deactivation, failed
    std::uint64_t proxy_loads = 0, proxy_unloads = 0, proxy_reads = 0, proxy_read_bytes = 0, proxy_late = 0, proxy_failures = 0;
    std::uint64_t proxy_held_bytes = 0, proxy_held_peak = 0;
    std::uint32_t proxies_wanted = 0, proxies_handed = 0;
};

// Every `chunk` below names a unit (WorldIndex::unit_count): one layer of a chunk, the chunk itself for its first layer.
class Residency {
public:
    Residency();
    ~Residency();  // stops the I/O thread and waits for the decode jobs; what was committed stays in the world
    // The first half of the end, without a wait. Only `closed` and the destructor follow, which waits for nothing once `closed` is true.
    void close();
    [[nodiscard]] bool closed() const noexcept;
    Residency(const Residency&) = delete;
    Residency& operator=(const Residency&) = delete;

    // Once, before the first update: the world's static block ids reserved, the I/O thread started. `index` must outlive this.
    [[nodiscard]] bool attach(ecs::World& world, const WorldIndex& index, PackageReader reader, const ResidencyProfile& profile, std::string& error);
    // The chunks change their world (manual 41, "A residency changes its world"); what is read stays. leave: rows and static blocks out of
    // it for `slice_ns`, true once none is left. drop_world: it is gone or going, nothing of it is touched. enter: a world after either.
    [[nodiscard]] bool leave(std::uint64_t tick, std::int64_t slice_ns);
    void drop_world(std::uint64_t tick);
    [[nodiscard]] bool enter(ecs::World& world, std::uint64_t tick, std::string& error);
    [[nodiscard]] const ecs::World* world() const noexcept;  // null before attach and between two worlds
    // Units loaded and kept activated whatever the sources say, after what these ask for; replaces the last list. A layer's state caps them.
    void keep_units(std::span<const std::uint32_t> units);
    [[nodiscard]] std::uint64_t stored_bytes(std::uint32_t unit) const noexcept;  // what the budget counts for it
    void places_changed() noexcept;  // a graph chunk of the index has another space: every source looks again where it is
    void keep_sources(bool on) noexcept;  // while on, an update leaves the sources where it saw them last: no chunk comes or goes
    // The start of a tick: the sources' cells, the wanted set when one changed, linger, deactivation, unload, the reads to issue.
    void update(ecs::World& world, std::uint64_t tick);
    // The sync point before physics.step: the activations due this tick, a late one by the profile's LatePolicy.
    void commit(ecs::World& world, std::uint64_t tick);
    // Instead of commit, on a thread that draws: activates the due chunk nearest to a source now, only one with all it needs; never waits.
    [[nodiscard]] bool commit_ready(ecs::World& world, std::uint64_t tick);
    // A client's ground ahead of its picture: the static block of the asked for, decoded unit nearest to a source goes into physics while its
    // assets still bind. False when none was left; never waits, and is timed by the reads, so not for a run compared by frame number.
    [[nodiscard]] bool commit_ground(ecs::World& world, std::uint64_t tick);

    [[nodiscard]] ChunkState state(std::uint32_t chunk) const noexcept;
    [[nodiscard]] bool activated(std::uint32_t chunk) const noexcept { return state(chunk) == ChunkState::Activated; }
    [[nodiscard]] bool requested(std::uint32_t chunk) const noexcept;  // an activation is queued for it
    [[nodiscard]] bool ground_in(std::uint32_t unit) const noexcept;   // its colliders stand in the world, activated or not, or it is read and has none
    [[nodiscard]] std::uint32_t pending_activations() const noexcept;  // the queued ones
    [[nodiscard]] std::string queued_names(bool due) const;            // the first four of them and how many more; `due`: only those whose tick is past
    // false for a Failed chunk: its sources are held at its border
    [[nodiscard]] bool enterable(std::uint32_t chunk) const noexcept { return state(chunk) != ChunkState::Failed; }
    // Whether a unit can become Activated here: its package is in this residency's content, its layer is Activated, it has not failed.
    [[nodiscard]] bool can_activate(std::uint32_t unit) const noexcept;
    [[nodiscard]] bool failed(std::uint32_t unit) const noexcept;  // Failed, or its read or decode failed and its Loading ends in Failed
    [[nodiscard]] Health health() const noexcept;
    [[nodiscard]] bool resident(ecs::Entity source) const noexcept;
    [[nodiscard]] bool settled() const noexcept;  // nothing in flight, queued or lingering: an update is the source compare alone
    [[nodiscard]] const ResidencyCounters& counters() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] core::Sha256 sequence_hash() const;  // over every TransitionRecord as (tick u64, chunk u32, transition u8)
    [[nodiscard]] std::span<const ecs::Entity> rows(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::string_view failure(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND;
    void keep_log(bool on);  // records every transition in `log`
    [[nodiscard]] std::span<const TransitionRecord> log() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::span<const LateRecord> late_log() const noexcept JAGE_LIFETIMEBOUND;  // the first 4096 stream-late activations
    // Test hook: the I/O thread sleeps this long before each read, so the reads come in late.
    void set_read_delay_ns(std::int64_t ns) noexcept;
    // For tests: every residency's package reads stand still, or fail, but for the units `spared` names.
    enum class ReadFault { None, Held, Failed };
    static void fault_reads(ReadFault fault, bool (*spared)(std::uint32_t unit) = nullptr) noexcept;
    // A client residency's asset side, set before attach; without one a client chunk binds nothing and is Loaded once decoded.
    void set_chunk_assets(const ChunkAssets& assets) noexcept;
    [[nodiscard]] std::uint32_t pending_assets() const noexcept;  // chunks decoded whose assets are not bound yet
    [[nodiscard]] std::uint32_t broken() const noexcept;          // the first chunk Failed, or whose read or decode (its proxies' too) failed, else kNoChunk
    [[nodiscard]] std::uint32_t pending_loads() const noexcept;   // Loading chunks whose read or decode can still finish (a bad one fails at its activation)
    [[nodiscard]] std::uint32_t pending_proxies() const noexcept; // proxy packages wanted and not handed to the asset side yet
    void pause_reads(bool on) noexcept;  // no new read is handed out while on: swap_packages waits for none once reads_unanswered is 0
    // A chunk due and not ready, by LatePolicy::Pend: its cell's units, for a caller that needs the ground under a source.
    [[nodiscard]] bool due(std::uint32_t chunk) const noexcept;
    [[nodiscard]] bool swapping(std::uint32_t chunk) const noexcept;  // its next package loads while the rows of the last one stay
    [[nodiscard]] std::uint32_t reads_unanswered() const noexcept;  // reads handed to the I/O thread whose bytes have not come back

    // Runtime layers: every layer starts Activated. A change recomputes the wanted set at the next update; each unit of the layer then
    // loads, activates or unloads through the queue and its budgets, so a toggle reaches the resident chunks over ticks, in queue order.
    bool set_layer_state(std::uint32_t layer, LayerState state);
    [[nodiscard]] LayerState layer_state(std::uint32_t layer) const noexcept;      // as set
    [[nodiscard]] LayerState layer_effective(std::uint32_t layer) const noexcept;  // capped by its parents
    [[nodiscard]] std::uint32_t layer_count() const noexcept;

    void set_hooks(const ChunkHooks& hooks) noexcept;
    [[nodiscard]] const WorldIndex* index() const noexcept;
    // The decoded package of a chunk that is loaded or activated, null otherwise.
    [[nodiscard]] const ServerPackage* package(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND;
    // Its bytes, which `package` points into, writable: navigation links its tiles in place (manual 47). Empty when `package` is null.
    [[nodiscard]] std::span<std::uint8_t> package_bytes(std::uint32_t chunk) noexcept JAGE_LIFETIMEBOUND;
    // An entity that moved into an activated chunk: owned by it (SceneOwner), destroyed with it, captured by its hooks.
    [[nodiscard]] bool adopt(ecs::World& world, std::uint32_t chunk, ecs::Entity e);
    // A static record of an activated chunk becomes an entity (StableId, Transform, Collider, owned by the chunk) and leaves the chunk's
    // static block, which is built again around its terrain on the calling thread; it stays out of the block through later activations.
    [[nodiscard]] ecs::Entity promote(ecs::World& world, std::uint32_t chunk, std::uint64_t stable, std::string& error);
    [[nodiscard]] std::span<const StaticPromotion> promotions() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool follow_promotions(std::span<const StaticPromotion> changes, bool reset, std::string& error);
    [[nodiscard]] bool promoted(std::uint32_t chunk, std::uint64_t stable) const noexcept;
    // A content patch of the profile's target's packages (`index` outlives it); `changed` lists the chunks swapped (manual 41).
    [[nodiscard]] bool swap_packages(ecs::World& world, const WorldIndex& index, PackageReader reader, std::uint64_t tick, std::vector<std::uint32_t>& changed, std::string& error);
    // Whether swap_packages would take `index`: the same grid and chunks and packages of this residency's target. Nothing changes.
    [[nodiscard]] bool check_swap(const WorldIndex& index, std::string& error) const;
    // One unit's package changed behind the same reader (the editor's edit). Under LatePolicy::Pend an activated client unit keeps its rows
    // until the new package is bound; else they go and the new package is committed now. A unit not activated reads it with its load.
    [[nodiscard]] bool refresh(ecs::World& world, std::uint32_t unit, std::uint64_t tick, std::string& error);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// A client follows its server's layer states (ClientReplication::layer_states, one LayerState value a layer): each one set, so every
// unit of a changed layer goes through the queue and its budgets as on the server. Returns how many layers changed.
std::uint32_t follow_layer_states(Residency& residency, std::span<const std::uint8_t> states);

// jage streaming soak <build>: the build library opens a server build and reads its packages (the streaming library does not link it).
struct OpenedBuild {
    std::vector<std::uint8_t> index;   // the world's world.jageworld
    std::vector<std::uint8_t> far_terrain;  // its terrain.jagefar, empty without terrain
    PackageReader reader;
    std::shared_ptr<void> keep;        // owns what the reader reads from
};
using BuildOpener = bool (*)(std::string_view build, std::string_view world, OpenedBuild& out, std::string& error);
void set_build_opener(BuildOpener opener) noexcept;
[[nodiscard]] BuildOpener build_opener() noexcept;

}  // namespace jage::streaming

JAGE_SCHEMA_TRAITS_NAMED(jage::streaming::StreamingSource, "StreamingSource");
JAGE_SCHEMA_TRAITS_NAMED(jage::streaming::ChunkStandIn, "ChunkStandIn");

JAGE_FP_STRICT_END
