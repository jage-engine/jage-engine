#include "jage/replication/anticheat.hpp"
// The server side of replication: connections, ghost capture on change versions, interest, snapshots against acknowledged baselines
// with bodies shared between connections on one baseline, inputs, events and lag compensation.
#include <algorithm>
#include <array>
#include <limits>
#include <climits>
#include <cstddef>
#include <cmath>
#include <cstring>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "jage/streaming/residency.hpp"
#include "internal.hpp"
#include "jage/replication/authority.hpp"
#include "jage/scripting/host.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"

namespace jage::replication {
using namespace detail;

namespace {

constexpr std::uint32_t kSentRing = 128;  // ticks an acknowledgement may take, as the client keeps its own
constexpr std::size_t kMostStale = 65536;  // ids beside the living ghosts a client may hold from times out of sending; past it the connection ends
constexpr std::uint8_t kNone = 0, kSpawning = 1, kLive = 2, kDespawning = 3;
constexpr std::uint32_t kNoSlot = 0xffffffffu;
constexpr std::int64_t kStallNs = 250'000'000;  // a silence from here on is a stall
constexpr std::uint8_t kItemSpawn = 1, kItemUpdate = 2, kItemDespawn = 3;
constexpr float kMostWeight = 1e6f;  // of each factor of a send priority: their product stays finite

struct Version {
    std::uint32_t version = 0;
    std::uint32_t layout = 0;  // the type's layout serial at capture
    NetTick tick{};
    std::uint32_t owner_offset = 0;  // the replay image follows the grid image when they have separate audiences
    std::vector<std::uint8_t> image;

    [[nodiscard]] const std::uint8_t* data(Audience audience) const {
        return image.data() + (audience == Audience::Owner ? owner_offset : 0);
    }
};

// A relevance radius of a ghost's own (manual 27, "Relevance radius of a type or an entity"); enter 0: it follows the general one.
struct Relevance {
    double enter = 0, leave = 0;          // along the ground
    double height = 0, leave_height = 0;  // above and below, 0 without a limit
};

struct OwnRadiusGhost {
    std::uint32_t slot = 0;
    Relevance reach;
};

double positive(float v) noexcept { return std::isfinite(v) && v > 0.0f ? static_cast<double>(v) : 0.0; }

Relevance relevance_of(float enter, float leave, float height, double general_margin) noexcept {
    Relevance r{positive(enter), positive(leave), positive(height), 0};
    if (r.enter <= 0) return {};
    if (r.leave <= r.enter) r.leave = r.enter + std::max(general_margin, r.enter * 0.05);
    if (r.height > 0) r.leave_height = r.height + (r.leave - r.enter);
    return r;
}

// A place in the world's coordinates and the way up there: y in a Local and a Flat world, off the ellipsoid in a Geodetic one.
struct Ground {
    schema::Vec3d at{}, up{0, 1, 0};
    Ground(scene::WorldSpace space, const schema::Vec3d& place) noexcept : at(place) {
        if (space != scene::WorldSpace::Geodetic) return;
        const core::geo::Mat3d enu = core::geo::enu_frame_at(place).enu;
        up = {enu.m[6], enu.m[7], enu.m[8]};
    }
    [[nodiscard]] bool reaches(const schema::Vec3d& p, double radius, double height) const noexcept {
        const double dx = p.x - at.x, dy = p.y - at.y, dz = p.z - at.z;
        const double h = dx * up.x + dy * up.y + dz * up.z;
        const double x = dx - up.x * h, y = dy - up.y * h, z = dz - up.z * h;
        return x * x + y * y + z * z <= radius * radius && (height <= 0 || std::abs(h) <= height);
    }
};

struct Ghost {
    std::int32_t id = 0;
    ecs::Entity entity{};
    GhostType* type = nullptr;
    const ecs::Archetype* archetype = nullptr;
    std::vector<Version> ring;
    std::uint32_t head = 0, count = 0, version = 0, grid_version = 0;
    NetGhostMode mode = NetGhostMode::Interpolated;
    std::int32_t owner = 0;
    std::uint32_t role = 1;    // counts the changes of owner and mode
    std::uint8_t hands = 0;    // counts the changes of owner alone, for the client's input
    std::uint64_t handed = 0;  // the capture that saw the last one
    bool travels = false;      // on its way to another server: no client is told that nobody owns it here
    float importance = 1;
    schema::Vec3 position{};
    schema::Vec3d world_position{};
    bool placed = false, always = false, live = false, auto_target = false;
    bool carrier = false;  // NetCarrier: a client holds it where a snapshot came without it, so no ring delays it
    bool rests = false;    // NetExtrapolation: its final state goes until two snapshots that carried it are acknowledged
    bool indexed = false;  // in the interest index of the last send: the lag compensation's reach cull finds it there
    bool has_entity_radius = false, own_radius = false;  // own_radius: of its entity or its type, as of the last send
    NetRelevanceRadius entity_radius{};
    bool enabled = true;  // the ECS enable bit of the newest version
    bool oversized_told = false;  // a record of it fit no snapshot, which a Warning said
    std::uint32_t known_by = 0;
    std::uint32_t rides = kNoSlot;  // a character's: the ghost it stands on, or is in the air off
    std::uint64_t seen = 0;
    NetTick spawn_tick{};

    [[nodiscard]] std::uint32_t version_for(Audience audience) const { return audience == Audience::Owner ? version : grid_version; }
    [[nodiscard]] const Version& latest() const { return ring[head]; }
    [[nodiscard]] const Version* find(std::uint32_t v) const {
        if (v == 0 || count == 0) return nullptr;
        const std::uint32_t back = version - v;
        if (back >= count) return nullptr;
        const auto n = static_cast<std::uint32_t>(ring.size());
        const Version& r = ring[(head + n - back) % n];
        return r.version == v ? &r : nullptr;
    }
    void push(NetTick tick, std::vector<std::uint8_t>& image, std::uint32_t owner_offset, bool grid_changed) {
        const auto n = static_cast<std::uint32_t>(ring.size());
        head = count == 0 ? 0 : (head + 1) % n;
        if (count < n) ++count;
        Version& r = ring[head];
        r.version = ++version;
        r.tick = tick;
        r.layout = type->layout;
        r.owner_offset = owner_offset;
        r.image.swap(image);
        if (grid_changed) grid_version = version;
    }
};

struct ClientGhost {
    std::int32_t id = 0;
    std::uint8_t state = kNone;
    std::uint32_t acked_version = 0;
    NetTick acked_tick{};
    float priority = 0;
    bool interest = false;
    Audience acked_audience = Audience::Other;  // a baseline encoded for another audience is no baseline
    std::uint32_t unacked = 0;                  // updates sent since the acknowledged version last moved
    NetTick sent_tick{};                        // the last snapshot that carried it, for the send rings
    std::uint32_t sent_version = 0;             // the version its last record carried
    std::uint32_t rest_version = 0;             // the newest version an acknowledged snapshot carried
    std::uint8_t rest_acks = 0;                 // acknowledged snapshots that carried rest_version, at most 2
    bool listed = false;                        // in its connection's `known`
    bool away = false;  // its owner's: held here while it travels, nothing of it is sent
    std::uint32_t role = 0;  // the ghost's role an acknowledged snapshot told
    std::uint32_t life = 0;  // how often it spawned there
    bool far_only = false;  // in interest by a radius of its own alone, beyond the general one
};

struct SentItem {
    std::uint32_t slot = 0;
    std::int32_t id = 0;
    std::uint32_t version = 0;
    std::uint8_t kind = 0;
    Audience audience = Audience::Other;
    std::uint32_t role = 0;  // the role the client has with it
};
struct Sent {
    NetTick tick{};
    bool acked = false;
    std::vector<SentItem> items;
};

// An event that arrived while its connection's admission was open: a typed event's value, or an event component's decoded image.
struct HeldEvent {
    std::uint64_t type = 0;
    std::vector<std::uint8_t> bytes;
    ReceivedEvent event{};
    bool component = false;
};

enum class VoiceRoute { Blocked, Resuming };

// A ghost whose record fits no datagram: the queueing tells it once, in slot order.
struct Oversized {
    std::uint32_t slot = 0;
    std::size_t cost = 0;
    bool spawn = false;
};

struct Connection {
    net::TokenClaims claims{};
    bool used = false, welcomed = false, in_game = false, in_game_requested = false, let_in = false;
    std::unordered_map<std::int32_t, VoiceRoute> voice_routes;
    std::size_t promotions_sent = 0;
    net::ClientIndex index = 0;
    ecs::Entity entity{};
    std::int32_t id = 0;
    std::vector<ClientGhost> ghosts;  // by ghost slot
    std::vector<std::uint32_t> known;  // the slots of ghosts not in state kNone, each once; kNone ones leave at the next send
    std::vector<std::int32_t> stale;   // ids its client may still hold from before it was out of sending, ascending: despawned first
    bool silenced = false;             // out of sending: it acknowledged nothing for its connection's silence time, until an acknowledgement brings something new
    bool heard = false;                // silenced and heard since: the next send holds despawns alone, for its client to acknowledge
    double ack_moved = -1;             // on the sending clock: the send that began its wait for an acknowledgement, or its newest one
    std::vector<Sent> sent = std::vector<Sent>(kSentRing);
    struct CommandRight {
        ecs::Entity entity;
        NetTick ended;        // its despawn
        bool untold = false;  // `ended` counts on an earlier timeline
    };
    std::unordered_map<std::int32_t, CommandRight> rights;
    NetTick newest_input{};
    NetTick newest_acked{};  // the newest snapshot it acknowledged
    float slack = 0;
    bool has_slack = false;
    std::int32_t margin_low = 0;  // the least margin of its newest input over the ticks taken since its last command
    bool margin_taken = false;
    NetTick last_command{};       // the tick that took its last command with an input
    bool after_gap = false;       // that command ended a gap longer than neutral_after
    bool restart_slack = false;   // the next reading is the slack's new estimate
    std::uint32_t events = 0;
    float command_tokens = -1;     // command messages it may still send; below 0 until the first tick fills it
    float stall_credit = -1;       // messages over the bucket that a stall explains; below 0 as above
    std::uint32_t invalid = 0;     // values outside their schema in the window since `invalid_since`
    NetTick invalid_since{};
    std::vector<std::uint32_t> interest, owned;
    std::uint32_t interp_delay = 0;
    bool version_ok = false;       // its version message matched: no admission, command, event or snapshot before
    bool refused = false;          // its version was refused: the server's went back, the close follows at close_at
    std::int64_t close_at = 0;
    std::int64_t connected_ns = 0;
    double event_credit = 0;       // events over the limit of a tick that its silences explain, one a tick of them
    NetTick notice_until{};
    bool close_requested = false;  // the game closed it (NetDisconnectRequest): its reason is this side's
    NetDisconnectReason close_reason = NetDisconnectReason::Requested;
    std::uint16_t close_game_code = 0;
    std::uint64_t snapshots = 0;
    std::size_t snapshot_debt = 0;  // bytes owed from earlier solo oversized spawn/keyframe sends
    std::vector<HeldEvent> held_events;  // in arrival order, until NetApproved
    std::uint32_t held_bytes = 0;
    bool held_dropped = false;           // refused before its approval: nothing it sends reaches the game
    bool held_full_told = false;         // its one Warning for a full hold
    std::uint32_t admission_events = 0;  // marked events read while its admission is open
    // the send's output, queued in slot order after the jobs
    std::vector<std::uint8_t> out;
    bool built = false;                  // out holds this send's snapshot
    std::size_t budget = 0;              // the transport's send budget, read before the jobs
    std::vector<Oversized> oversized;
};

struct InputSlot {
    ecs::Entity entity{};
    InputHistory history;
    std::vector<std::uint8_t> applied;  // running counts already applied
    std::int32_t connection = 0;
    std::uint32_t clears = 0;  // of the history, seen
    bool ended = false;        // the body went to another owner: what this connection sends next is a new stream
    std::uint32_t life = 0;    // the body's life on the client that writes it
};

struct Candidate {
    float priority = 0;
    std::uint32_t slot = 0;
    bool spawn = false;
    Audience audience = Audience::Other;
    bool resting = false;  // an unchanged final state repeated until two acknowledgements
    bool carrier = false;  // NetCarrier
    bool first = false;    // one near a focus or under a character in sight: taken first, up to half of the snapshot
    bool taken = false;
    bool far_only = false;  // behind every other one
};

// A ghost a snapshot carries, written in id order once the budget chose it.
struct Chosen {
    std::int32_t id = 0;
    std::uint32_t slot = 0, back = 0;
    const BitWriter* body = nullptr;
    bool spawn = false;
    Audience audience = Audience::Other;
};

// One body of a ghost in this send: its baseline version, its audience and its bits.
struct SharedBody {
    std::uint32_t base = 0;
    Audience audience = Audience::Other;
    BitWriter bits;
};
// A ghost slot's bodies of one send; the first connection that needs one encodes it under the lock, the others read it.
struct BodySlot {
    std::mutex busy;
    std::uint64_t send = 0;
    std::uint32_t used = 0;
    std::vector<std::unique_ptr<SharedBody>> bodies;
};

// What one worker counted in a send, added to the stats after the jobs.
struct SendCounts {
    std::uint64_t slot_visits = 0, keyframes = 0, rest_repeats = 0, updates = 0, shared_bodies = 0, encoded_bodies = 0;
    double sets_ns = 0, encode_ns = 0;
};

// One worker's scratch for snapshots and command messages, kept between ticks.
struct WorkerScratch {
    std::vector<Candidate> candidates;
    std::unordered_map<std::int32_t, float> pair_weights;  // the connection's NetConnectionPriority, by ghost id
    std::vector<Chosen> chosen;
    std::vector<std::uint32_t> query_out, interest_next, known;  // known: slots a connection began to know
    std::vector<std::uint8_t> interest_far;
    std::vector<Ground> grounds;  // of the foci, where a ghost has a radius of its own
    std::vector<std::uint32_t> ridden;  // the slots under the characters of a connection's interest
    std::vector<std::uint64_t> mark;
    std::uint64_t epoch = 0;
    std::vector<schema::Vec3d> focus;
    BitWriter head, spawns, despawns, updates;
    Interest::Scratch query;
    std::vector<std::uint64_t> type_bytes;  // by GhostType::index
    SendCounts counts;
    std::vector<std::uint8_t> image, before;
};

// A command message read ahead of its turn: what on_commands reads, nothing it decides.
struct ParsedEntry {
    NetTick at{};
    Decoded decoded = Decoded::Ok;
    bool in_schema = false;
    std::uint32_t image = 0, size = 0;  // the image's offset into ParsedCommands::images and its bytes
};
struct ParsedGroup {
    std::int32_t ghost_id = 0;
    std::uint64_t type = 0;
    const Program* commands = nullptr;
    const Program* full = nullptr;
    bool refused = false;  // unreadable, no program or too many entries
    std::uint32_t first = 0, entries = 0;
};
struct ParsedCommands {
    bool complete = false;  // false: a type without a cached program, the apply reads the message itself
    std::uint64_t revision = 0;  // schema::registration_revision when read
    bool header = false, nacks_ok = false, end_ok = false;
    NetTick ack{};
    std::uint32_t mask = 0, line = 0, delay = 0;
    std::vector<std::int32_t> nacks;
    std::vector<ParsedGroup> groups;
    std::vector<ParsedEntry> entries;
    std::vector<std::uint8_t> images;
};

// A transport event of this receive, its bytes copied out of the transport.
struct Drained {
    net::Event::Kind kind = net::Event::Kind::None;
    net::ClientIndex client = 0;
    std::uint8_t channel = 0;
    net::DisconnectReason reason = net::DisconnectReason::None;
    std::uint16_t game_code = 0;
    std::uint64_t client_id = 0;
    std::size_t at = 0, size = 0;
    std::int32_t parsed = -1;  // a command message's entry in Impl::parsed
};

struct CommandPrograms {
    const Program* commands = nullptr;
    const Program* full = nullptr;
};

// The send period of a rate: 0 gives `zero`, a rate at or above the simulation rate every tick; false for one that does not divide it.
bool period_of(std::uint32_t send_hz, std::uint32_t hz, std::uint32_t zero, std::uint32_t& period) noexcept {
    if (send_hz == 0) period = zero;
    else if (send_hz >= hz) period = 1;
    else if (hz % send_hz == 0) period = hz / send_hz;
    else return false;
    return true;
}

// Ascending ids as differences; the first against 0.
void write_ids_delta(BitWriter& w, std::int32_t& last, std::int32_t id) {
    w.varint(static_cast<std::uint32_t>(id - last));
    last = id;
}

}  // namespace

// a refused version's close follows its reply after the zone refusal's 2.5 s (manual 33); its line comes at most every 10 s per mask
constexpr std::int64_t kRefusalCloseNs = 2'500'000'000;
constexpr std::int64_t kRefusalLineNs = 10'000'000'000;

struct ServerReplication::Impl final : EntityMap {
    ServerReplication* self = nullptr;
    std::unique_ptr<Protection> protection;
    std::unique_ptr<Authority> authority;
    ecs::World& world;
    std::uint64_t world_id;  // what the destructor unbinds by: the world may have gone first
    sim::Simulation& sim;
    net::Server& transport;
    ServerConfig config;
    bool voice_relay = false;
    std::function<std::int64_t()> clock;
    std::uint64_t session = 0;
    GhostTypes types;
    Interest interest;
    std::vector<std::uint8_t> layer_states;  // the streamed world's runtime layers, in every snapshot (manual 27, "Runtime layers")
    LagCompensation lag;
    std::vector<Ghost> ghosts;
    std::vector<std::uint32_t> free_slots;
    std::unordered_map<std::uint64_t, std::uint32_t> slot_of_entity;
    std::uint32_t carrier_ghosts = 0;  // NetCarrier ghosts at the last capture
    std::unordered_map<std::int32_t, std::uint32_t> slot_of_id;
    std::int32_t next_ghost = 1, next_connection = 1;
    std::vector<Connection> connections;
    // out of play on the server, shown enabled to clients; with a tick its owner predicts on and is sent no state after it
    std::unordered_map<std::uint64_t, NetTick> held;
    std::unordered_map<std::int32_t, std::uint32_t> connection_of_id;
    std::unordered_map<std::uint64_t, InputSlot> inputs;  // key: entity id ^ type
    std::vector<ReceivedEvent> received;
    std::vector<std::pair<ecs::Entity, NetTick>> event_entities, closing;
    std::vector<NetConnectionEvent> connection_events;
    NetRelevancyMode relevancy = NetRelevancyMode::Disabled;
    std::unordered_set<std::uint64_t> relevancy_pairs;
    ecs::Entity singleton{};
    ServerStats stats;
    NonFiniteReport non_finite;
    streaming::ResidencyLookup residency_lookup;
    std::unique_ptr<ecs::Query> ghost_query, disconnect_query, awaits_query, carried_query;
    std::unordered_map<std::uint64_t, std::unique_ptr<ecs::Query>> event_queries;
    std::uint32_t last_capture_tick = 0;
    std::uint64_t epoch = 0;
    std::uint64_t step = 0;      // the running one, whose low 32 bits are the tick
    NetTick tick{};
    NetTick received_tick{};     // the tick of the receive before: a tick not past it is a restored earlier step
    std::uint32_t timeline = 1;  // 1 plus those restores; every snapshot names it, a command names the one it acknowledges (0: none yet)
    std::uint32_t send_period = 1;
    std::uint32_t own_period = 1;   // from ServerConfig::send_hz, what NetSendSettings::send_hz 0 means
    std::uint32_t send_hz_read = 0;  // NetSendSettings::send_hz as last read
    NetTick last_send{}, next_send{};  // one schedule for every connection; before the first send the period's phase from tick 1
    std::array<std::uint32_t, 8> rejected{};  // send_hz values warned about, so each warns once
    struct RefusalLog {
        std::int64_t last = 0;
        std::uint32_t more = 0;
        bool told = false;
    };
    std::array<RefusalLog, 64> refusal_log{};  // the version refusal's line per mask of differing parts, at most one every 10 s
    std::uint32_t rejected_count = 0, rejected_next = 0;
    // per send
    std::vector<std::unique_ptr<BodySlot>> body_slots;  // by ghost slot
    std::uint64_t send_serial = 0;
    std::vector<std::uint8_t> scratch, packet, last_snapshot;
    std::vector<InterestGhost> placed;
    std::vector<std::uint32_t> global;
    std::vector<OwnRadiusGhost> own_radius;
    std::vector<Connection*> active;  // the in-game connections of a send, by slot
    // per job worker, then one for a thread outside the pool (manual 27, "The tick on the job workers")
    std::vector<std::unique_ptr<WorkerScratch>> worker_scratch;
    unsigned scratch_workers = 1;
    // per receive: the transport's events with their bytes, the command messages read ahead
    std::vector<Drained> drained;
    std::vector<std::uint8_t> drained_bytes;
    std::vector<std::uint32_t> to_parse;
    std::vector<ParsedCommands> parsed;
    ParsedCommands serial_parse;
    std::vector<std::int32_t> stale_gone;  // the stale ids one acknowledged snapshot despawned
    double sending_seconds = 0;            // the clock a connection's wait for an acknowledgement is counted on
    NetTick sending_tick{};
    std::unordered_map<std::uint64_t, CommandPrograms> command_programs;  // by command type, emptied when the schema registration moves
    std::uint64_t command_programs_revision = 0;
    bool digest_on = false;
    core::Sha256Stream digest;
    // per-tick buffers kept between ticks, so a steady state allocates nothing
    std::vector<std::uint8_t> command_before, event_image;
    std::vector<std::uint64_t> event_cells;
    std::vector<net::ClientIndex> drop_scratch;
    std::vector<ecs::Entity> fresh_scratch, event_sent;
    std::vector<Connection*> release_scratch;
    std::vector<std::uint8_t> lag_wp_scratch;
    std::unordered_set<std::uint64_t> refused_transform_only;
    scene::WorldSpace world_space = scene::WorldSpace::Local;
    BitWriter event_writer;
    std::int64_t window_start = 0;

    [[nodiscard]] scene::WorldSpace active_world_space() const noexcept {
        return world_space != scene::WorldSpace::Local ? world_space : scene::world_space(world);
    }

    bool refuse_transform_only(std::uint64_t type_hash, std::string_view type_name, bool has_parent, bool has_transform, bool has_world_position) {
        if (active_world_space() == scene::WorldSpace::Local || has_parent || !has_transform || has_world_position) return false;
        if (refused_transform_only.insert(type_hash).second) {
            core::emit(core::Severity::Error, "replication",
                       "ghost type '" + std::string(type_name) + "' has Transform without WorldPosition in a Flat/Geodetic world; add WorldPosition");
        }
        return true;
    }

    Impl(ecs::World& w, sim::Simulation& s, net::Server& t, ServerConfig c, std::function<std::int64_t()> clk)
        : world(w), world_id(w.id()), sim(s), transport(t), config(c), clock(std::move(clk)), interest(c.cell_size), lag(c.lag_ticks) {
        if (config.world_space != scene::WorldSpace::Local) {
            scene::set_world_space(world, config.world_space);
            world_space = config.world_space;
        } else {
            world_space = scene::world_space(world);
            config.world_space = world_space;
        }
        interest.use_geodetic(world_space == scene::WorldSpace::Geodetic);
        lag.set_world_space(world_space);
        if (config.world != nullptr) interest.use_world(*config.world, config.interest_hops);
        config.world = nullptr;
        lag.watch_origin(world);
        connections.resize(transport.max_clients());
        const std::uint32_t hz = sim.clock().base_hz;
        if (!period_of(config.send_hz, hz, 1, send_period)) {
            send_period = 1;
            warn_send_hz(config.send_hz);
        }
        own_period = send_period;
        if (config.history < 2) config.history = 2;
        ghost_query = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, false});
        carried_query = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<scene::WorldPosition>(), ecs::type_id<ecs::Parent>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, true});
        awaits_query = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<NetAwaitsCommand>()}, {}, {}, {}, false});
        disconnect_query = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetDisconnectRequest>()}, {}, {}, {}, false});
        singleton = world.create<NetTime, NetTickRate, NetWorldInfo, NetDriver, NetRelevancy, NetProtocolVersion, NetSendSettings>();
        NetTickRate* rate = world.get<NetTickRate>(singleton);
        rate->simulation_hz = hz;
        rate->send_hz = hz / send_period;
        world.get<NetWorldInfo>(singleton)->role = NetRole::Server;
        *world.get<NetProtocolVersion>(singleton) = protocol_version(config.game_version);
        announce_version();
        NetSendSettings* send = world.get<NetSendSettings>(singleton);
        send->snapshot_bytes = config.snapshot_bytes;
        send->enter_radius = config.enter_radius;
        send->leave_radius = config.leave_radius;
        send->distance_priority = config.distance_priority;
        send->owned_priority = config.owned_priority;
        send->ring1_radius = config.rings[0].radius;
        send->ring1_interval = config.rings[0].interval;
        send->ring2_radius = config.rings[1].radius;
        send->ring2_interval = config.rings[1].interval;
        send->ring3_radius = config.rings[2].radius;
        send->ring3_interval = config.rings[2].interval;
        send->carrier_radius = config.carrier_radius;
    }

    // What this server compares of a client's code and engine build, once at its start (manual 27, "Protocol version").
    void announce_version() const {
        const NetProtocolVersion& v = *world.get_read<NetProtocolVersion>(singleton);
        const scripting::RunningCode code = scripting::running_code();
        if (code.kind == scripting::CodeKind::None)
            core::emit(core::Severity::Info, "replication", "the server compares clients' code when its game code is known at the handshake");
        else if (code.kind == scripting::CodeKind::Untrusted)
            core::emit(core::Severity::Warning, "replication", "this server's game code has no sources hash (" + code.detail + "): clients' code is not compared");
        else if (code.kind == scripting::CodeKind::Unknown)
            core::emit(core::Severity::Warning, "replication", "the game assembly " + code.detail + " carries no sources hash (built outside jage script build): clients' code is not compared");
        if (v.build == 0) core::emit(core::Severity::Info, "replication", "this server's engine build is unknown (built outside a checkout of the engine): clients' engine build is not compared");
        for (const AcceptedVersion& a : config.accept) {
            if (a.part == VersionPart::Code)
                core::emit(core::Severity::Warning, "replication", "this server admits clients of code " + code_text(a.value) + " beside its own " + code_text(v.code) + " (--accept-code)");
            else
                core::emit(core::Severity::Warning, "replication", "this server admits clients of engine build " + build_text(a.value) + " beside its own " + build_text(v.build) + " (--accept-build)");
        }
    }

    [[nodiscard]] std::uint64_t to_wire(std::uint64_t entity) const override {
        const auto it = slot_of_entity.find(entity);
        return it == slot_of_entity.end() ? 0 : static_cast<std::uint64_t>(static_cast<std::uint32_t>(ghosts[it->second].id));
    }
    [[nodiscard]] std::uint64_t from_wire(std::uint64_t ghost) const override {
        const auto it = slot_of_id.find(static_cast<std::int32_t>(ghost));
        return it == slot_of_id.end() || !ghosts[it->second].live ? 0 : ghosts[it->second].entity.id();
    }

    [[nodiscard]] Connection* connection_by_id(std::int32_t id) {
        const auto it = connection_of_id.find(id);
        return it == connection_of_id.end() ? nullptr : &connections[it->second];
    }
    [[nodiscard]] Connection* connection_by_entity(ecs::Entity e) {
        if (!world.alive(e)) return nullptr;
        const NetConnectionId* id = world.get_read<NetConnectionId>(e);
        return id == nullptr ? nullptr : connection_by_id(id->value);
    }

    void set_session(std::uint64_t s) {
        session = s;
        world.get<NetWorldInfo>(singleton)->session = s;
        world.get<NetDriver>(singleton)->session = s;
        world.get<NetRelevancy>(singleton)->session = s;
        for (Connection& c : connections)
            if (c.used && world.alive(c.entity)) world.get<NetConnection>(c.entity)->session = s;
    }

    void send_bytes(net::ClientIndex to, std::uint8_t channel, const BitWriter& w) {
        packet.clear();
        w.copy_to(packet);
        (void)queue(to, channel, packet);
    }

    // Everything the server hands the transport passes here, in one order whatever the worker count; the digest sees it in that order.
    net::SendResult queue(net::ClientIndex to, std::uint8_t channel, std::span<const std::uint8_t> bytes) {
        if (digest_on) {
            std::uint8_t head[9];
            const auto size = static_cast<std::uint32_t>(bytes.size());
            for (std::uint32_t i = 0; i < 4; ++i) {
                head[i] = static_cast<std::uint8_t>(static_cast<std::uint32_t>(to) >> (8 * i));
                head[5 + i] = static_cast<std::uint8_t>(size >> (8 * i));
            }
            head[4] = channel;
            digest.update(std::span<const std::uint8_t>(head, sizeof head));
            digest.update(bytes);
        }
        return transport.send(to, channel, bytes);
    }

    // The programs of a command's type through a cache that a new schema registration empties; a type without them is not kept.
    void refresh_programs() {
        if (const std::uint64_t revision = schema::registration_revision(); revision != command_programs_revision) {
            command_programs.clear();
            command_programs_revision = revision;
        }
    }
    [[nodiscard]] CommandPrograms programs_of(std::uint64_t type) {
        refresh_programs();
        if (const auto it = command_programs.find(type); it != command_programs.end()) return it->second;
        const CommandPrograms p{command_program(type), full_program(type)};
        if (p.commands != nullptr && p.full != nullptr) command_programs.emplace(type, p);
        return p;
    }
    [[nodiscard]] const CommandPrograms* cached_programs(std::uint64_t type) const noexcept {
        if (schema::registration_revision() != command_programs_revision) return nullptr;
        const auto it = command_programs.find(type);
        return it == command_programs.end() ? nullptr : &it->second;
    }

    [[nodiscard]] static unsigned pool_workers() noexcept { return jobs::started() ? std::max(1u, jobs::worker_count()) : 1u; }

    // Scratch for `workers` workers and a thread outside the pool, emptied for a send or a receive.
    void prepare_scratch(unsigned workers, bool for_send) {
        scratch_workers = workers;
        while (worker_scratch.size() < static_cast<std::size_t>(workers) + 1) worker_scratch.push_back(std::make_unique<WorkerScratch>());
        if (!for_send) return;
        const std::size_t n_types = types.all().size();
        for (std::size_t i = 0; i <= workers; ++i) {
            WorkerScratch& w = *worker_scratch[i];
            w.counts = SendCounts{};
            w.known.clear();
            w.type_bytes.assign(n_types, 0);
            if (w.mark.size() < ghosts.size()) w.mark.resize(ghosts.size(), 0);
        }
    }
    [[nodiscard]] WorkerScratch& scratch_here() noexcept {
        const unsigned w = jobs::current_worker();
        return *worker_scratch[w < scratch_workers ? w : scratch_workers];
    }

    // --- receive ------------------------------------------------------------------------------

    void on_connected(const net::Event& e) {
        if (e.client >= connections.size()) connections.resize(transport.max_clients());
        Connection& c = connections[e.client];
        c = Connection{};
        c.used = true;
        c.index = e.client;
        c.connected_ns = now_or(clock);
        c.id = next_connection++;
        c.ghosts.resize(ghosts.size());
        connection_of_id[c.id] = e.client;
        c.entity = world.create<NetConnection, NetConnectionId, NetCommandTarget, NetAuthority>();
        NetConnection* nc = world.get<NetConnection>(c.entity);
        nc->slot = e.client;
        nc->state = NetLinkState::Connected;
        nc->client_id = e.client_id;
        nc->session = session;
        world.get<NetConnectionId>(c.entity)->value = c.id;
        // the token's claims, for the admission of a hosted server
        world.add(c.entity, ecs::type_id<NetTicket>());
        *world.get<NetTicket>(c.entity) = ticket_of(e.data);
        c.claims = net::read_claims(e.data);
        BitWriter w;
        w.write(static_cast<std::uint8_t>(Msg::Welcome), 8);
        w.varint(static_cast<std::uint64_t>(c.id));
        w.varint(step);
        w.varint(sim.clock().base_hz);
        w.varint(sim.clock().base_hz / send_period);
        w.varint(config.keyframe_ticks);
        w.varint(config.neutral_after);
        w.write(static_cast<std::uint8_t>(active_world_space()), 8);
        send_bytes(e.client, kChannelReliable, w);
        c.welcomed = true;
        ++stats.connections;
        connection_events.push_back(NetConnectionEvent{c.entity, c.id, NetLinkState::Connected, NetDisconnectReason::None, 0});
    }

    void on_disconnected(const net::Event& e) {
        Connection& c = connections[e.client];
        if (!c.used) return;
        for (std::uint32_t slot = 0; slot < c.ghosts.size() && slot < ghosts.size(); ++slot)
            if (c.ghosts[slot].state != kNone && c.ghosts[slot].id == ghosts[slot].id && ghosts[slot].known_by > 0) --ghosts[slot].known_by;
        protection->leave(static_cast<std::uint32_t>(c.id));
        const NetDisconnectReason reason = c.close_requested ? c.close_reason : detail::reason_of(e.reason, false);
        if (e.reason == net::DisconnectReason::Timeout)
            core::emit(core::Severity::Info, "replication", "connection " + std::to_string(c.id) + " closed (timeout): nothing was heard from its client, which is told so if it still runs");
        if (world.alive(c.entity)) {
            NetConnection& connection = *world.get<NetConnection>(c.entity);
            connection.state = NetLinkState::Disconnected;
            connection.game_code = e.game_code;
            connection.reason = reason;
            world.set_component_enabled(c.entity, ecs::type_id<NetConnectionId>(), false);
            if (world.has<NetInGame>(c.entity)) world.remove(c.entity, ecs::type_id<NetInGame>());
            if (world.has<NetClientStanding>(c.entity)) world.remove(c.entity, ecs::type_id<NetClientStanding>());
            closing.emplace_back(c.entity, tick);
        }
        connection_events.push_back(NetConnectionEvent{c.entity, c.id, NetLinkState::Disconnected, reason, e.game_code});
        connection_of_id.erase(c.id);
        for (auto& speaker : connections) speaker.voice_routes.erase(c.id);
        if (stats.connections > 0) --stats.connections;
        stats.events_dropped += c.held_events.size();
        c = Connection{};
    }

    // The client's packets say that nobody plays there: its connection shows since when, and nothing once it runs again.
    void show_standing(const Connection& c) {
        const std::int64_t stood = transport.client_stood_ns(c.index);
        const bool shown = world.has<NetClientStanding>(c.entity);
        if (stood < 0) {
            if (shown) world.remove(c.entity, ecs::type_id<NetClientStanding>());
            return;
        }
        if (!shown) world.add(c.entity, ecs::type_id<NetClientStanding>());
        world.get<NetClientStanding>(c.entity)->seconds = static_cast<float>(static_cast<double>(stood) / 1e9);
    }

    // Out of the game, but its client still has ghosts: they go as despawns until it acknowledged them. A closing notice stands over them.
    [[nodiscard]] static bool leaving(const Connection& c) noexcept {
        return !c.in_game && !(c.known.empty() && c.stale.empty()) && !c.notice_until.valid();
    }

    // Its ghosts are given up, so no slot waits for an acknowledgement that never comes; what its client holds goes as despawns once it is heard.
    void take_out(Connection& c) {
        for (std::uint32_t slot = 0; slot < c.ghosts.size(); ++slot) {
            ClientGhost& cg = c.ghosts[slot];
            if (cg.state != kNone) {
                c.stale.push_back(cg.id);
                if (slot < ghosts.size() && ghosts[slot].id == cg.id && ghosts[slot].known_by > 0) --ghosts[slot].known_by;
            }
            cg = ClientGhost{.id = cg.id, .life = cg.life};  // the presses of what it still drives count on from this life
        }
        std::sort(c.stale.begin(), c.stale.end());
        c.stale.erase(std::unique(c.stale.begin(), c.stale.end()), c.stale.end());
        c.known.clear();
        c.interest.clear();
        for (Sent& sent : c.sent) {
            sent.items.clear();
            sent.acked = true;
        }
        c.snapshot_debt = 0;
        c.silenced = true;
        c.heard = false;
        c.ack_moved = -1;
        ++stats.taken_out;
        core::emit(core::Severity::Info, "replication", "connection " + std::to_string(c.id) + " acknowledged no snapshot for " + std::to_string(transport.client_timeout_ns(c.index) / 1'000'000'000) +
                                                            " s, the silence its connection allows: it is out of sending and starts anew when its client is heard again");
        if (c.stale.size() > ghosts.size() + kMostStale) transport.disconnect(c.index, net::DisconnectReason::Timeout);
    }

    // True when the connection gets no snapshot in this send: it is out of sending or was taken out now, after as long without an
    // acknowledgement as its connection may be silent. A silent one has ended by then; this one is held by packets that acknowledge nothing.
    [[nodiscard]] bool unheard(Connection& c) {
        if (c.silenced) return !std::exchange(c.heard, false);
        if (c.ack_moved < 0) c.ack_moved = sending_seconds;
        const std::int64_t allowed = transport.client_timeout_ns(c.index);
        if (allowed <= 0 || (sending_seconds - c.ack_moved) * 1e9 <= static_cast<double>(allowed)) return false;
        take_out(c);
        return true;
    }

    [[nodiscard]] bool owns(const Connection& c, ecs::Entity target) {
        // a disabled body takes no command and no event, as it takes no input
        if (!world.alive(target) || !world.enabled(target)) return false;
        const NetOwner* o = world.get_read<NetOwner>(target);
        // a body another connection owns is never this one's, whatever its command target still names
        if (o != nullptr && o->connection != 0 && o->connection != c.id) return false;
        if (const NetCommandTarget* t = world.get_read<NetCommandTarget>(c.entity); t != nullptr && t->target.id == target.id()) return true;
        return o != nullptr && o->connection == c.id;
    }

    void update_rights(Connection& c) {
        const auto* t = world.get_read<NetCommandTarget>(c.entity);
        const auto target = t ? ecs::Entity::from_id(t->target.id) : ecs::Entity{};
        if (owns(c, target)) {
            if (const auto* g = world.get_read<NetGhost>(target)) c.rights[g->id] = {target, {}, false};
        }
        for (auto& [id, right] : c.rights) {
            if (!right.ended.valid() && !world.alive(right.entity)) right.ended = tick;
        }
        std::erase_if(c.rights, [&](const auto& pair) { return knows_ended(c, pair.second); });
    }
    static bool knows_ended(const Connection& c, const Connection::CommandRight& right) {
        return right.ended.valid() && !right.untold && c.newest_acked.valid() && c.newest_acked.newer_than(right.ended);
    }
    // A client goes on naming a body it once controlled, disabled or handed on, until it hears of the despawn.
    static bool was_its_own(const Connection& c, std::int32_t ghost) {
        const auto it = c.rights.find(ghost);
        return it != c.rights.end() && !knows_ended(c, it->second);
    }

    // A value outside its schema: counted, told once a second per connection, and a connection that keeps sending them is closed.
    void invalid_input(Connection& c, std::string_view what, std::uint64_t type) {
        authority->report(c.entity, core::fnv1a64("protocol.range"), 1, 0, type);
        ++stats.inputs_invalid;
        const std::uint32_t window = std::max<std::uint32_t>(1, sim.clock().base_hz);
        if (!c.invalid_since.valid() || tick.since(c.invalid_since) >= static_cast<std::int32_t>(window)) {
            c.invalid_since = tick;
            c.invalid = 0;
            core::emit(core::Severity::Warning, "replication", "connection " + std::to_string(c.id) + " sent " + std::string(what) + " outside its schema (non-finite or out of range): refused");
        }
        if (++c.invalid == config.max_invalid_per_second + 1) {
            core::emit(core::Severity::Warning, "replication", "connection " + std::to_string(c.id) + " sent more than " + std::to_string(config.max_invalid_per_second) + " invalid values in a second: disconnected");
            transport.disconnect(c.index, net::DisconnectReason::ProtocolError);
        }
    }

    // Reads a command message as far as on_commands goes and decides nothing; `fill` may look a program up, else only the cache answers.
    void parse_commands(BitReader& r, ParsedCommands& out, WorkerScratch& s, bool fill) {
        out.complete = true;
        out.revision = command_programs_revision;
        out.header = out.nacks_ok = out.end_ok = false;
        out.nacks.clear();
        out.groups.clear();
        out.entries.clear();
        out.images.clear();
        out.ack = NetTick{static_cast<std::uint32_t>(r.varint())};
        out.mask = static_cast<std::uint32_t>(r.read(32));
        out.line = static_cast<std::uint32_t>(r.varint());
        out.delay = static_cast<std::uint32_t>(r.varint());
        out.header = r.ok();
        if (!out.header) return;
        const std::uint64_t nacks = r.varint();
        for (std::uint64_t i = 0; i < nacks && i < 64 && r.ok(); ++i) out.nacks.push_back(static_cast<std::int32_t>(r.varint()));
        out.nacks_ok = r.ok() && nacks <= 64;
        if (!out.nacks_ok) return;
        const std::uint64_t groups = r.varint();
        for (std::uint64_t g = 0; g < groups && r.ok() && g < kMaxCommandGroups; ++g) {
            ParsedGroup& pg = out.groups.emplace_back();
            pg.ghost_id = static_cast<std::int32_t>(r.varint());
            pg.type = r.read(64);
            const std::uint64_t count = r.varint();
            CommandPrograms programs;
            if (fill) {
                programs = programs_of(pg.type);
            } else if (const CommandPrograms* cached = cached_programs(pg.type)) {
                programs = *cached;
            } else {
                out.complete = false;
                return;
            }
            pg.commands = programs.commands;
            pg.full = programs.full;
            if (!r.ok() || pg.commands == nullptr || pg.full == nullptr || count > kMaxCommandEntries) {
                pg.refused = true;
                return;
            }
            pg.first = static_cast<std::uint32_t>(out.entries.size());
            NetTick at{};
            const std::uint8_t* prev = nullptr;
            for (std::uint64_t i = 0; i < count && r.ok(); ++i) {
                ParsedEntry& e = out.entries.emplace_back();
                at.value = i == 0 ? static_cast<std::uint32_t>(r.varint()) : at.value + static_cast<std::uint32_t>(r.varint());
                e.at = at;
                e.decoded = decode_checked(*pg.commands, prev, r, s.image);
                if (e.decoded != Decoded::Ok) {
                    r.fail();
                    break;
                }
                s.before = s.image;
                prev = s.before.data();
                e.in_schema = within_schema(*pg.full, s.image.data());
                e.image = static_cast<std::uint32_t>(out.images.size());
                e.size = static_cast<std::uint32_t>(s.image.size());
                out.images.insert(out.images.end(), s.image.begin(), s.image.end());
            }
            pg.entries = static_cast<std::uint32_t>(out.entries.size()) - pg.first;
        }
        out.end_ok = r.ok();
    }

    // `ahead`: the message read on the job workers; incomplete or absent, it is read here.
    void on_commands(Connection& c, BitReader& r, const ParsedCommands* ahead) {
        if (c.command_tokens < 0) c.command_tokens = static_cast<float>(std::max<std::uint32_t>(1, config.command_burst));
        if (c.command_tokens < 1) {
            // what a stall held back arrives at once
            if (c.stall_credit >= 1) c.stall_credit -= 1;
            else authority->report(c.entity, core::fnv1a64("protocol.flood"), 1, 0);
            ++stats.commands_dropped;
            return;
        }
        c.command_tokens -= 1;
        ++stats.commands;
        if (ahead == nullptr || !ahead->complete || ahead->revision != schema::registration_revision()) {
            parse_commands(r, serial_parse, *worker_scratch[0], true);
            ahead = &serial_parse;
        }
        const ParsedCommands& m = *ahead;
        if (!m.header) return;
        c.heard = c.silenced;
        // written before the client saw the restore: its acknowledgements and inputs name the old timeline's ticks
        if (m.line != 0 && m.line != timeline) {
            ++stats.commands_of_old_timeline;
            return;
        }
        if (c.silenced && m.line != 0 && m.ack.valid() && (!c.newest_acked.valid() || m.ack.newer_than(c.newest_acked)) && c.sent[m.ack.value % kSentRing].tick == m.ack) {
            c.silenced = false;
            c.newest_acked = m.ack;
        }
        if (m.line != 0) process_ack(c, m.ack, m.mask);
        // the delay drives lag compensation: never past its history
        c.interp_delay = std::min(m.delay, config.lag_ticks);
        // ghosts whose baseline the client lost: the next update is a keyframe
        for (const std::int32_t id : m.nacks) {
            const auto it = slot_of_id.find(id);
            if (it == slot_of_id.end() || it->second >= c.ghosts.size() || c.ghosts[it->second].id != id) continue;
            c.ghosts[it->second].acked_version = 0;
        }
        if (!m.nacks_ok) return;
        NetTick newest{};
        bool bad_tick = false;  // one report a message, however many groups miss the window
        for (const ParsedGroup& pg : m.groups) {
            if (pg.refused) {
                authority->report(c.entity, core::fnv1a64("protocol.route"), 1, 0, pg.type);
                ++stats.inputs_refused;
                return;
            }
            const Program* p = pg.commands;
            const std::uint64_t type = pg.type;
            ecs::Entity target{};
            if (pg.ghost_id == 0) {
                if (const NetCommandTarget* t = world.get_read<NetCommandTarget>(c.entity)) target = ecs::Entity::from_id(t->target.id);
            } else {
                target = ecs::Entity::from_id(from_wire(static_cast<std::uint64_t>(pg.ghost_id)));
            }
            const bool mine = is_input(type) && protection->ready(static_cast<std::uint32_t>(c.id)) && owns(c, target);
            // out of the game it steers nothing, and may not have heard of that yet
            const bool allowed = mine && world.has<NetInGame>(c.entity);
            InputSlot* slot = nullptr;
            if (allowed) {
                const auto found = inputs.find(target.id() ^ type);
                slot = found != inputs.end() && found->second.entity.id() == target.id() && found->second.history.type() == type ? &found->second : nullptr;
                // a new owner starts a fresh history: nothing queued or counted by the previous one carries over; a game's stream it takes over
                std::uint32_t life = 0;
                const bool known = knows(c, target, life);
                if (slot != nullptr && slot->connection == 0) {
                    slot->connection = c.id;
                    slot->life = life;
                }
                if (slot == nullptr || slot->connection != c.id || slot->ended || slot->life != life) {
                    slot = nullptr;
                    if (known) slot = &(inputs[target.id() ^ type] = InputSlot{target, InputHistory(type, 128), std::vector<std::uint8_t>(p->type->size, 0), c.id, 0, false, life});
                    else ++stats.inputs_refused;
                }
            } else {
                // 0 is the command target the server set, so it claims no body
                if (!mine && (!is_input(type) || (pg.ghost_id != 0 && !was_its_own(c, pg.ghost_id)))) authority->report(c.entity, core::fnv1a64("protocol.ownership"), pg.ghost_id, 0, type);
                ++stats.inputs_refused;
            }
            for (std::uint32_t k = pg.first; k < pg.first + pg.entries; ++k) {
                const ParsedEntry& e = m.entries[k];
                if (e.decoded != Decoded::Ok) {
                    if (e.decoded == Decoded::NonFinite) invalid_input(c, "an input", type);
                    break;
                }
                const NetTick at = e.at;
                // the history holds 128 ticks back and the window a client may lead by ahead; a tick outside it is not this client's input
                const std::int32_t lead = at.valid() ? at.since(tick) : std::numeric_limits<std::int32_t>::min();
                if (slot == nullptr) continue;
                if (lead <= -128 || lead > static_cast<std::int32_t>(std::min(config.max_input_lead, 127u))) {
                    if (!bad_tick) authority->report(c.entity, core::fnv1a64("protocol.tick"), lead, lead <= -128 ? -127.0 : std::min(config.max_input_lead, 127u), type);
                    bad_tick = true;
                    ++stats.inputs_refused;
                    continue;
                }
                if (!e.in_schema) {
                    invalid_input(c, "an input", type);
                    continue;
                }
                slot->history.add(at, std::span<const std::uint8_t>(m.images.data() + e.image, e.size));
                if (at.newer_than(newest) || !newest.valid()) newest = at;
            }
        }
        if (!m.end_ok) { authority->report(c.entity, core::fnv1a64("protocol.range"), 1, 0); ++stats.inputs_refused; return; }
        if (newest.valid()) {
            // ticks the newest input arrived ahead of the tick it is for (the tick being received is simulated next)
            const std::int32_t arrival = newest.since(tick);
            // the slack is the least margin the ticks taken since the last command had, so a packet per frame reads the margin before the next
            const bool gap = c.last_command.valid() && tick.since(c.last_command) > static_cast<std::int32_t>(config.neutral_after);
            if (c.margin_taken || !c.has_slack) {
                // one long gap says nothing of the commands around it: its own margin is left out and the next is the estimate; gaps in a row fold
                if (c.has_slack && gap && !c.after_gap) c.restart_slack = true;
                else {
                    const auto s = static_cast<float>(c.margin_taken ? std::max(c.margin_low, -static_cast<std::int32_t>(config.neutral_after)) : arrival);
                    const bool fold = c.has_slack && (gap || !(c.restart_slack || c.after_gap));
                    c.slack = std::clamp(fold ? c.slack + (s - c.slack) * 0.2f : s, -128.0f, static_cast<float>(std::min(config.max_input_lead, 127u)));
                    c.has_slack = true;
                    c.restart_slack = false;
                }
                c.margin_taken = false;
            }
            if (tick != c.last_command) c.after_gap = gap;  // a bunch of commands is one arrival
            c.last_command = tick;
            if (arrival < 0) ++stats.inputs_late;
            c.newest_input = newest;
        }
    }

    void process_ack(Connection& c, NetTick newest, std::uint32_t mask) {
        if (!newest.valid()) return;
        for (std::uint32_t i = 0; i <= 32; ++i) {
            if (i > 0 && (mask >> (i - 1) & 1u) == 0) continue;
            const NetTick t{newest.value - i};
            if (!t.valid()) continue;
            Sent& s = c.sent[t.value % kSentRing];
            if (s.tick != t || s.acked) continue;
            s.acked = true;
            c.ack_moved = sending_seconds;
            if (!c.newest_acked.valid() || t.newer_than(c.newest_acked)) c.newest_acked = t;
            stale_gone.clear();
            for (const SentItem& it : s.items)
                if (it.slot == kNoSlot && it.kind == kItemDespawn) stale_gone.push_back(it.id);
            if (!stale_gone.empty()) {
                const auto left = std::set_difference(c.stale.begin(), c.stale.end(), stale_gone.begin(), stale_gone.end(), c.stale.begin());
                c.stale.erase(left, c.stale.end());
            }
            for (const SentItem& it : s.items) {
                if (it.slot >= c.ghosts.size()) continue;
                ClientGhost& cg = c.ghosts[it.slot];
                if (cg.id != it.id) continue;
                if (it.kind == kItemSpawn && cg.state == kSpawning) {
                    cg.state = kLive;
                    cg.acked_version = it.version;
                    cg.acked_tick = t;
                    cg.acked_audience = it.audience;
                    cg.unacked = 0;
                } else if (it.kind == kItemUpdate && cg.state == kLive &&
                           (it.version > cg.acked_version || (it.version == cg.acked_version && it.audience != cg.acked_audience))) {
                    cg.acked_version = it.version;
                    cg.acked_tick = t;
                    cg.acked_audience = it.audience;
                    cg.unacked = 0;
                }
                if (it.kind != kItemDespawn && cg.state == kLive) cg.role = std::max(cg.role, it.role);
                if (it.kind != kItemDespawn && cg.state == kLive && it.slot < ghosts.size() && ghosts[it.slot].rests && ghosts[it.slot].id == it.id) count_rest(cg, it, t);
                if (it.kind == kItemDespawn && cg.state == kDespawning) {
                    cg.state = kNone;
                    if (it.slot < ghosts.size() && ghosts[it.slot].id == it.id && ghosts[it.slot].known_by > 0) --ghosts[it.slot].known_by;
                }
            }
        }
    }

    // Acknowledged snapshots that carried a ghost's newest version: the second makes it the baseline of that snapshot's tick.
    static void count_rest(ClientGhost& cg, const SentItem& it, NetTick t) noexcept {
        if (it.version > cg.rest_version) {
            cg.rest_version = it.version;
            cg.rest_acks = 1;
        } else if (it.version == cg.rest_version && cg.rest_acks < 2) {
            ++cg.rest_acks;
            if (it.version == cg.acked_version && it.audience == cg.acked_audience && t.newer_than(cg.acked_tick)) {
                cg.acked_tick = t;
                cg.unacked = 0;
            }
        }
    }

    void on_event(Connection& c, BitReader& r, bool reliable) {
        if (++c.events > config.max_events_per_tick) {
            // what a stall held back arrives at once
            if (c.event_credit >= 1) c.event_credit -= 1;
            else {
                authority->report(c.entity, core::fnv1a64("protocol.flood"), c.events, config.max_events_per_tick);
                core::emit(core::Severity::Warning, "replication", "connection " + std::to_string(c.id) + " sent more than " + std::to_string(config.max_events_per_tick) + " events in a tick: disconnected");
                ++stats.events_overflow_closed;
                ++stats.events_refused;
                transport.disconnect(c.index, net::DisconnectReason::ProtocolError);
                return;
            }
        }
        const std::uint64_t type = r.read(64);
        const Program* p = full_program(type);
        const schema::Type* t = schema::find_type(type);
        auto refused = [&] {
            authority->report(c.entity, core::fnv1a64("protocol.route"), 1, 0, type);
            ++stats.events_refused;
        };
        if (!r.ok() || p == nullptr || t == nullptr) { refused(); return; }
        // only a type a client may send is decoded at all
        const bool routed = t->is_event ? t->route == schema::EventRoute::ClientToServer : t->is_component && (event_component_routes(type) & kRouteToServer) != 0;
        if (!routed) { refused(); return; }
        std::vector<std::uint8_t>& image = event_image;
        if (const Decoded d = decode_checked(*p, nullptr, r, image); d != Decoded::Ok) {
            ++stats.events_refused;
            if (d == Decoded::NonFinite) invalid_input(c, "an event", type);
            return;
        }
        if (!within_schema(*p, image.data())) {
            ++stats.events_refused;
            invalid_input(c, "an event", type);
            return;
        }
        const auto offset = authority->target_offset(type);
        event_cells.clear();
        entity_cells(*p, image.data(), event_cells, offset);
        for (const std::uint64_t ghost : event_cells) {
            if (ghost == 0 || owns(c, ecs::Entity::from_id(from_wire(ghost)))) continue;
            if (ghost > INT32_MAX || !was_its_own(c, static_cast<std::int32_t>(ghost)))
                authority->report(c.entity, core::fnv1a64("protocol.ownership"), 1, 0, type);
            ++stats.events_refused;
            return;
        }
        if (offset != UINT32_MAX) {
            std::uint64_t ghost = 0;
            std::memcpy(&ghost, image.data() + offset, sizeof ghost);
            const auto slot = slot_of_id.find(static_cast<std::int32_t>(ghost));
            const auto entity = ecs::Entity::from_id(from_wire(ghost));
            if (!ghost || ghost > INT32_MAX || slot == slot_of_id.end() || slot->second >= c.ghosts.size() ||
                !c.ghosts[slot->second].interest || c.ghosts[slot->second].id != static_cast<std::int32_t>(ghost) ||
                !world.alive(entity) || !world.enabled(entity)) {
                // no target, or one the client still shows
                const bool shown = ghost == 0 || !c.in_game || (ghost <= INT32_MAX && slot != slot_of_id.end() && slot->second < c.ghosts.size() &&
                                                               c.ghosts[slot->second].id == static_cast<std::int32_t>(ghost) && c.ghosts[slot->second].state != kNone);
                if (!shown) authority->report(c.entity, core::fnv1a64("protocol.ownership"), 1, 0, type);
                ++stats.events_refused;
                return;
            }
        }
        (void)reliable;
        ++stats.events_received;
        const bool open = admission_open(c);
        if (open && c.held_dropped) { ++stats.events_dropped; return; }
        if (open && t->admission && ++c.admission_events > config.held.admission_events) {
            core::emit(core::Severity::Warning, "replication", "connection " + std::to_string(c.id) + " sent more than " + std::to_string(config.held.admission_events) +
                                                                   " admission events before its admission was decided: disconnected");
            authority->report(c.entity, core::fnv1a64("protocol.flood"), c.admission_events, config.held.admission_events, type);
            ++stats.held_overflow_closed;
            ++stats.events_dropped;
            drop_held(c);
            transport.disconnect(c.index, net::DisconnectReason::ProtocolError);
            return;
        }
        if (type == ecs::type_id<AntiCheatClientMessage>()) {
            AntiCheatClientMessage m;
            restore(*p, image.data(), &m, this);
            if (reliable) protection->receive(static_cast<std::uint32_t>(c.id), m.provider, m.bytes, m.length);
            return;
        }
        const bool waits = open && !t->admission;
        if (t->is_event) {
            ReceivedEvent ev{c.entity, type, std::vector<std::uint8_t>(t->size), false};
            if (t->trivial || t->copy == nullptr) std::memcpy(ev.value.data(), t->defaults, t->size);
            else t->copy(ev.value.data(), t->defaults);
            restore(*p, image.data(), ev.value.data(), this);
            if (waits) hold(c, HeldEvent{type, {}, std::move(ev), false});
            else if (authority->event(c.entity, *t, ev.value.data())) received.push_back(std::move(ev));
            else ++stats.events_refused;
        } else if (waits) {
            hold(c, HeldEvent{type, image, {}, true});
        } else {
            create_event_entity(c, type, *p, image.data());
        }
    }

    void create_event_entity(const Connection& c, std::uint64_t type, const Program& p, const std::uint8_t* image) {
        const ecs::TypeId components[] = {type, ecs::type_id<NetEventSource>()};
        const ecs::Entity e = world.create(components);
        if (void* v = world.get(e, type)) {
            restore(p, image, v, this);
            if (!authority->event(c.entity, *p.type, v)) {
                world.destroy(e);
                ++stats.events_refused;
                return;
            }
        }
        world.get<NetEventSource>(e)->connection.id = c.entity.id();
        event_entities.emplace_back(e, tick);
    }

    // --- events held while an admission is open (manual 27, "Events and RPCs") ---------------

    [[nodiscard]] bool admission_open(const Connection& c) const { return !protection->ready(static_cast<std::uint32_t>(c.id)) || (config.require_approval && !world.has<NetApproved>(c.entity)); }

    void hold(Connection& c, HeldEvent&& e) {
        const std::uint64_t bytes = std::uint64_t{c.held_bytes} + (e.component ? e.bytes.size() : e.event.value.size());
        if (c.held_events.size() >= config.held.events || bytes > config.held.bytes) {
            if (!c.held_full_told)
                core::emit(core::Severity::Warning, "replication", "connection " + std::to_string(c.id) + " sent more than " + std::to_string(config.held.events) + " events or " +
                                                                       std::to_string(config.held.bytes) + " bytes before its admission was decided: the rest is dropped until it is decided");
            c.held_full_told = true;
            ++stats.held_overflow_dropped;
            ++stats.events_dropped;
            return;
        }
        c.held_bytes = static_cast<std::uint32_t>(bytes);
        c.held_events.push_back(std::move(e));
        ++stats.events_held;
        stats.held_bytes_max = std::max<std::uint64_t>(stats.held_bytes_max, bytes);
    }

    void drop_held(Connection& c) noexcept {
        stats.events_dropped += c.held_events.size();
        std::vector<HeldEvent>().swap(c.held_events);
        c.held_bytes = 0;
        c.held_dropped = true;
    }

    // The held events of every connection approved since: before this receive's poll, so arrival order holds; across connections by id.
    void release_held() {
        auto& order = release_scratch;
        order.clear();
        for (Connection& c : connections)
            if (c.used && !c.held_events.empty() && !c.held_dropped && world.alive(c.entity) && !admission_open(c)) order.push_back(&c);
        std::sort(order.begin(), order.end(), [](const Connection* a, const Connection* b) { return a->id < b->id; });
        for (Connection* c : order) {
            for (HeldEvent& e : c->held_events) {
                const Program* p = e.component ? full_program(e.type) : nullptr;
                if (e.component && p == nullptr) { ++stats.events_dropped; continue; }
                if (e.component) create_event_entity(*c, e.type, *p, e.bytes.data());
                else {
                    const auto* t = schema::find_type(e.type);
                    if (!t || !authority->event(c->entity, *t, e.event.value.data())) { ++stats.events_refused; continue; }
                    e.event.connection = c->entity;
                    received.push_back(std::move(e.event));
                }
                ++stats.events_released;
            }
            std::vector<HeldEvent>().swap(c->held_events);
            c->held_bytes = 0;
        }
    }

    bool may_talk(const Connection& c) const {
        return c.used && c.version_ok && !c.close_requested && c.in_game && transport.connected(c.index) &&
               world.alive(c.entity) && world.has<NetInGame>(c.entity) && !admission_open(c);
    }

    void relay_voice(Connection& sender, std::span<const std::uint8_t> data) {
        if (!voice_relay || data.size() <= 4 || data.size() > kVoiceBytes + 4 || !may_talk(sender)) return;
        JAGE_PROFILE_ZONE("net.voice.relay", "net");
        std::array<std::uint8_t, kVoiceBytes + 8> out;
        for (unsigned i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>(static_cast<std::uint32_t>(sender.id) >> (8 * i));
        std::copy(data.begin(), data.end(), out.begin() + 4);
        for (const Connection& peer : connections) {
            if (peer.index == sender.index || !may_talk(peer)) continue;
            auto size = data.size() + 4;
            if (const auto route = sender.voice_routes.find(peer.id); route != sender.voice_routes.end()) {
                if (route->second == VoiceRoute::Blocked) continue;
                // The recovery frame belongs to the blocked interval.
                size = std::min(size, std::size_t{9} + data[4]);
                sender.voice_routes.erase(route);
            }
            (void)queue(peer.index, kChannelVoice, {out.data(), size});
        }
    }

    // A message after a stall of the route or of this server: a game that sends an event every tick has as many on their way. A client that
    // sends any packet meanwhile has none, so keepalives save up nothing and the token's timeout bounds the longest.
    void note_heard(Connection& c) {
        const std::int64_t silent = transport.take_silence(c.index);
        if (silent < kStallNs) return;
        const double hz = sim.clock().base_hz, ticks = static_cast<double>(silent) * hz / 1e9;
        c.event_credit = std::max(ticks, std::min(c.event_credit + ticks, net::kSilenceSeconds * hz));
    }

    void on_message(const net::Event& e, const ParsedCommands* ahead) {
        Connection& c = connections[e.client];
        // a connection closed in this poll applies nothing more it sent
        if (!c.used || c.notice_until.valid() || e.data.empty() || !transport.connected(e.client)) return;
        note_heard(c);
        if (e.channel == kChannelVoice) return relay_voice(c, e.data);
        BitReader r(e.data);
        const auto kind = static_cast<Msg>(r.read(8));
        switch (kind) {
            case Msg::Commands: if (e.channel == kChannelSnapshot && c.version_ok) on_commands(c, r, ahead); break;
            case Msg::InGame: c.in_game_requested = true; break;
            case Msg::Version: on_version(c, r, e.channel); break;
            case Msg::Event: if (c.version_ok) on_event(c, r, e.channel == kChannelReliable); else ++stats.events_refused; break;
            default: break;
        }
    }

    // The client's protocol version: one exact message on the reliable channel. Another version is refused with the server's own in reply
    // and closed with VersionMismatch 2.5 s later (an eighth of the slots, at least one, wait so), a malformed one with ProtocolError at once.
    void on_version(Connection& c, BitReader& r, std::uint8_t channel) {
        if (c.version_ok || c.refused) return;
        NetProtocolVersion theirs;
        const detail::VersionRead read = channel == kChannelReliable ? detail::read_version(r, theirs) : detail::VersionRead::Malformed;
        if (read == detail::VersionRead::Malformed) {
            core::emit(core::Severity::Warning, "replication", "connection " + std::to_string(c.id) + " sent a malformed protocol version: disconnected");
            transport.disconnect(c.index, net::DisconnectReason::ProtocolError);
            return;
        }
        NetProtocolVersion& ours = *world.get<NetProtocolVersion>(singleton);
        const std::uint32_t game = ours.game;
        ours = protocol_version(game);
        const std::uint32_t mask = read == detail::VersionRead::OtherEngine ? kVersionEngine : refused_parts(theirs, ours, config.accept);
        if (mask != 0) {
            refuse(c, mask, theirs, ours, read == detail::VersionRead::OtherEngine);
            return;
        }
        if (ours.code != 0 && theirs.code != ours.code)
            core::emit(core::Severity::Info, "replication", "connection " + std::to_string(c.id) + " runs code " + code_text(theirs.code) + ", admitted by --accept-code");
        if (ours.build != 0 && theirs.build != ours.build)
            core::emit(core::Severity::Info, "replication", "connection " + std::to_string(c.id) + " runs engine build " + build_text(theirs.build) + ", admitted by --accept-build");
        c.version_ok = true;
        protection->join(c.entity, static_cast<std::uint32_t>(c.id), c.claims);
    }

    void refuse(Connection& c, std::uint32_t mask, const NetProtocolVersion& theirs, const NetProtocolVersion& ours, bool other_engine) {
        ++stats.versions_refused;
        const std::int64_t now = now_or(clock);
        RefusalLog& log = refusal_log[mask & 63u];
        if (!log.told || now - log.last >= kRefusalLineNs) {
            std::string line = detail::refusal_line(c.id, mask, theirs, ours, other_engine, scripting::running_code());
            if (log.more != 0) line += " (" + std::to_string(log.more) + " more of this kind since the last line)";
            core::emit(core::Severity::Warning, "replication", line);
            log.told = true;
            log.last = now;
            log.more = 0;
        } else {
            ++log.more;
        }
        std::uint32_t waiting = 0;
        for (const Connection& o : connections)
            if (o.used && o.refused) ++waiting;
        // an eighth of the slots, and at least one, so a server of fewer than 8 slots still tells a refused client why
        if (waiting >= std::max<std::uint32_t>(1, transport.max_clients() / 8)) {
            transport.disconnect(c.index, net::DisconnectReason::VersionMismatch);
            return;
        }
        BitWriter w;
        detail::write_version(w, ours);
        send_bytes(c.index, kChannelReliable, w);
        ++stats.version_replies;
        c.refused = true;
        c.close_at = now + kRefusalCloseNs;
    }

    // The game's send settings, read at every receive: a value out of its range keeps the previous one.
    void read_send_settings() {
        const NetSendSettings* s = world.get_read<NetSendSettings>(singleton);
        if (s == nullptr) return;
        const auto finite = [](float v) { return v == v && v - v == 0; };
        config.snapshot_bytes = std::max<std::uint32_t>(128, s->snapshot_bytes);
        if (finite(s->enter_radius)) config.enter_radius = s->enter_radius;
        if (finite(s->leave_radius)) config.leave_radius = s->leave_radius;
        if (finite(s->distance_priority) && s->distance_priority >= 0) config.distance_priority = s->distance_priority;
        if (finite(s->carrier_radius) && s->carrier_radius >= 0) config.carrier_radius = s->carrier_radius;
        if (finite(s->owned_priority) && s->owned_priority >= 0) config.owned_priority = s->owned_priority > 0 ? std::min(s->owned_priority, kMostWeight) : 1.0f;  // 0: a field left out
        const float radii[3] = {s->ring1_radius, s->ring2_radius, s->ring3_radius};
        const std::uint32_t intervals[3] = {s->ring1_interval, s->ring2_interval, s->ring3_interval};
        for (std::size_t i = 0; i < 3; ++i) config.rings[i] = SendRing{finite(radii[i]) && radii[i] > 0 ? radii[i] : 0, std::max<std::uint32_t>(1, intervals[i])};
        if (s->send_hz != send_hz_read) {
            send_hz_read = s->send_hz;
            const std::uint32_t hz = sim.clock().base_hz, old = send_period;
            if (period_of(send_hz_read, hz, own_period, send_period)) {
                world.get<NetTickRate>(singleton)->send_hz = hz / send_period;
                // the new period counts from the last send; one already passed keeps the old interval to its end
                if (send_period != old && last_send.valid() && tick.since(last_send) <= static_cast<std::int32_t>(send_period)) next_send = tick_at(last_send.value + send_period);
            } else if (std::find(rejected.begin(), rejected.begin() + static_cast<std::ptrdiff_t>(rejected_count), send_hz_read) == rejected.begin() + static_cast<std::ptrdiff_t>(rejected_count)) {
                rejected[rejected_next] = send_hz_read;
                rejected_next = (rejected_next + 1) % static_cast<std::uint32_t>(rejected.size());
                rejected_count = std::min<std::uint32_t>(rejected_count + 1, static_cast<std::uint32_t>(rejected.size()));
                warn_send_hz(send_hz_read);
            }
        }
    }

    void warn_send_hz(std::uint32_t wanted) const {
        const std::uint32_t hz = sim.clock().base_hz;
        core::emit(core::Severity::Warning, "replication",
                   "send_hz " + std::to_string(wanted) + " does not divide the simulation rate " + std::to_string(hz) + ": the rate stays " + std::to_string(hz / send_period));
    }

    // Ticks between two sends of a ghost at distance d from the nearest focus: the interval of the furthest ring it is beyond.
    [[nodiscard]] std::uint32_t ring_interval(float d) const noexcept {
        std::uint32_t interval = 1;
        for (const SendRing& ring : config.rings)
            if (ring.radius > 0 && d > ring.radius) interval = std::max(interval, ring.interval);
        return interval;
    }

    // An arrived body starts with its owner's first command: until then it stands as it came, so the owner's replay starts from the same state.
    void start_arrived() {
        std::vector<ecs::Entity>& waiting = fresh_scratch;
        waiting.clear();
        awaits_query->each_chunk([&](ecs::ChunkView& v) { waiting.insert(waiting.end(), v.entities().begin(), v.entities().end()); });
        for (const ecs::Entity e : waiting) {
            NetAwaitsCommand* a = world.get<NetAwaitsCommand>(e);
            const NetOwner* o = world.get_read<NetOwner>(e);
            const bool first = std::any_of(inputs.begin(), inputs.end(), [&](const auto& s) { return s.second.entity.id() == e.id() && s.second.connection != 0 && s.second.history.at(tick) != nullptr; });
            if (!first && a->ticks != 0 && o != nullptr && o->connection > 0) {
                --a->ticks;
                if (world.has<Simulated>(e)) world.remove(e, ecs::type_id<Simulated>());
                continue;
            }
            world.remove(e, ecs::type_id<NetAwaitsCommand>());
            if (!world.has<Simulated>(e)) world.add(e, ecs::type_id<Simulated>());
        }
    }

    void apply_inputs() {
        for (auto it = inputs.begin(); it != inputs.end();) {
            InputSlot& s = it->second;
            if (!world.alive(s.entity)) { it = inputs.erase(it); continue; }
            // a connection that lost the target, or is gone, steers it no more: its queued ticks go (0: the server's own stream)
            if (s.connection != 0 && !s.history.empty()) {
                Connection* owner = connection_by_id(s.connection);
                if (owner == nullptr || !owns(*owner, s.entity)) s.history.clear();
            }
            // the game's own stream counts from nothing after a clear, a client's goes on
            if (s.clears != s.history.clears()) {
                s.clears = s.history.clears();
                if (s.connection == 0) std::fill(s.applied.begin(), s.applied.end(), std::uint8_t{0});
            }
            const std::uint64_t type = s.history.type();
            const CommandPrograms* cached = cached_programs(type);
            const Program* p = cached != nullptr ? cached->full : full_program(type);
            const InputEntry* entry = s.history.at(tick);
            if (p != nullptr && !world.enabled(s.entity)) {
                // a disabled target takes no input: its presses are spent, so none fires when it is enabled again
                if (entry != nullptr && world.has(s.entity, type)) {
                    command_before.assign(p->type->size, 0);
                    to_presses(type, command_before.data(), entry->value.data(), s.applied.data());
                }
                ++it;
                continue;
            }
            void* value = world.get(s.entity, type);
            if (p == nullptr || value == nullptr) { ++it; continue; }
            if (entry != nullptr && tick.since(entry->tick) <= static_cast<std::int32_t>(config.neutral_after)) {
                restore(*p, entry->value.data(), value, this);
                to_presses(type, static_cast<std::uint8_t*>(value), entry->value.data(), s.applied.data());
                if (s.connection != 0)
                    if (const auto* c = connection_by_id(s.connection)) authority->presses(c->entity, *p->type, value);
                if (entry->tick == tick) ++stats.inputs_applied;
                else ++stats.inputs_missing;
            } else {
                // no input for a while: a neutral one, so the avatar never freezes on the last held keys
                restore(*p, p->defaults.data(), value, this);
                to_presses(type, static_cast<std::uint8_t*>(value), s.applied.data(), s.applied.data());
                ++stats.inputs_missing;
                ++stats.inputs_neutral;
            }
            ++it;
        }
    }

    // A restored earlier step: what each connection acknowledged and sent names the old ticks, so baselines start again from keyframes.
    void start_timeline() {
        ++timeline;
        ++stats.timelines;
        core::counter("net.repl.server.timelines", "net", 1);
        for (auto& [key, s] : inputs) {
            s.history.restart();
            std::fill(s.applied.begin(), s.applied.end(), std::uint8_t{0});
        }
        lag.forget();
        for (Connection& c : connections) {
            if (!c.used) continue;
            for (Sent& s : c.sent) {
                s.tick = NetTick{};
                s.acked = false;
                s.items.clear();
            }
            c.newest_acked = NetTick{};
            for (auto& [id, right] : c.rights) right.untold = true;
            c.newest_input = NetTick{};
            c.margin_taken = false;
            c.margin_low = 0;
            c.last_command = NetTick{};
            c.after_gap = c.restart_slack = false;
            c.invalid_since = NetTick{};
            c.invalid = 0;
            for (ClientGhost& cg : c.ghosts) {
                cg.acked_version = 0;
                cg.acked_tick = NetTick{};
                cg.unacked = 0;
                cg.sent_tick = NetTick{};
                cg.sent_version = 0;
                cg.rest_version = 0;
                cg.rest_acks = 0;
            }
        }
        core::emit(core::Severity::Info, "replication",
                   "the simulation went back to tick " + std::to_string(tick.value) + " from " + std::to_string(received_tick.value) + ": snapshot timeline " + std::to_string(timeline) +
                       ", every connection's ghosts go as keyframes again");
    }

    void dispatch(const net::Event& e, const ParsedCommands* ahead) {
        if (e.kind == net::Event::Kind::Connected) on_connected(e);
        else if (e.kind == net::Event::Kind::Disconnected) on_disconnected(e);
        else if (e.kind == net::Event::Kind::Message) on_message(e, ahead);
    }

    // Every event the transport holds, in its order, with the bytes copied: its spans last only to its next poll.
    void drain() {
        drained.clear();
        drained_bytes.clear();
        to_parse.clear();
        net::Event e;
        while (transport.poll(e)) {
            Drained d{e.kind, e.client, e.channel, e.reason, e.game_code, e.client_id, drained_bytes.size(), e.data.size(), -1};
            drained_bytes.insert(drained_bytes.end(), e.data.begin(), e.data.end());
            if (e.kind == net::Event::Kind::Message && e.channel == kChannelSnapshot && !e.data.empty() && e.data[0] == static_cast<std::uint8_t>(Msg::Commands) &&
                e.client < connections.size() && connections[e.client].version_ok) {
                d.parsed = static_cast<std::int32_t>(to_parse.size());
                to_parse.push_back(static_cast<std::uint32_t>(drained.size()));
            }
            drained.push_back(d);
        }
    }

    // The command messages read before any is applied: on the job workers from the cached programs, else here.
    void parse_ahead() {
        if (parsed.size() < to_parse.size()) parsed.resize(to_parse.size());
        stats.commands_read_ahead += to_parse.size();
        const unsigned workers = pool_workers();
        prepare_scratch(workers, false);
        const auto one = [this](std::size_t k, WorkerScratch& s, bool fill) {
            const Drained& d = drained[to_parse[k]];
            BitReader r(std::span<const std::uint8_t>(drained_bytes.data() + d.at, d.size));
            (void)r.read(8);
            parse_commands(r, parsed[k], s, fill);
        };
        if (workers < 2 || to_parse.size() < 2) {
            for (std::size_t k = 0; k < to_parse.size(); ++k) one(k, *worker_scratch[0], true);
            return;
        }
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{"net.repl.server.parse", "net", to_parse.size(), 0, [&](std::size_t begin, std::size_t end) {
                                                     WorkerScratch& s = scratch_here();
                                                     for (std::size_t k = begin; k < end; ++k) one(k, s, false);
                                                 },
                                                 &done});
        jobs::wait(done);
    }

    void receive() {
        JAGE_PROFILE_ZONE("net.repl.server.receive", "net");
        const std::int64_t t0 = now_or(clock), cost0 = platform::monotonic_ns();
        step = sim.step() + 1;
        tick = NetTick{static_cast<std::uint32_t>(step)};
        if (received_tick.valid() && !tick.newer_than(received_tick)) start_timeline();
        received_tick = tick;
        authority->begin();
        if (last_send.valid() && last_send.newer_than(tick)) last_send = next_send = NetTick{};  // a restored earlier step starts the schedule again
        received.clear();
        connection_events.clear();
        read_send_settings();
        refresh_programs();
        // event entities nobody consumed in two ticks go
        for (std::size_t i = 0; i < event_entities.size();) {
            if (!world.alive(event_entities[i].first)) { event_entities[i] = event_entities.back(); event_entities.pop_back(); continue; }
            if (tick.since(event_entities[i].second) >= 2) {
                world.destroy(event_entities[i].first);
                event_entities[i] = event_entities.back();
                event_entities.pop_back();
                continue;
            }
            ++i;
        }
        for (std::size_t i = 0; i < closing.size();) {
            if (tick.since(closing[i].second) >= 1) {
                if (world.alive(closing[i].first)) world.destroy(closing[i].first);
                closing[i] = closing.back();
                closing.pop_back();
                continue;
            }
            ++i;
        }
        const auto burst = static_cast<float>(std::max<std::uint32_t>(1, config.command_burst));
        const auto stall = static_cast<float>(net::kSilenceSeconds * sim.clock().base_hz);
        bool any_held = false;
        for (Connection& c : connections) {
            if (c.used && world.alive(c.entity)) update_rights(c);
            c.events = 0;
            c.stall_credit = c.stall_credit < 0 ? stall : std::min(stall, c.stall_credit + 1);
            c.command_tokens = c.command_tokens < 0 ? burst : std::min(burst, c.command_tokens + 2);
            any_held = any_held || !c.held_events.empty();
        }
        // connections the game asked to close
        auto& drop = drop_scratch;
        drop.clear();
        disconnect_query->each_chunk([&](ecs::ChunkView& v) {
            const auto ncs = v.get_read<NetConnection>();
            const auto requests = v.get_read<NetDisconnectRequest>();
            for (std::size_t i = 0; i < v.count; ++i) {
                const net::ClientIndex slot = ncs[i].slot;
                if (slot >= connections.size() || !connections[slot].used || connections[slot].entity.id() != v.entities()[i].id()) continue;
                Connection& c = connections[slot];
                if (c.notice_until.valid() && c.notice_until.newer_than(tick)) continue;
                if (!c.close_requested) {
                    c.close_requested = true;
                    c.close_reason = requests[i].reason == NetDisconnectReason::None ? NetDisconnectReason::Requested : requests[i].reason;
                    c.close_game_code = requests[i].game_code;
                }
                if (admission_open(c)) drop_held(c);
                drop.push_back(slot);
            }
        });
        for (const net::ClientIndex i : drop) transport.disconnect(i, detail::wire_reason(connections[i].close_reason), connections[i].close_game_code);
        // a refused version's delayed close, before the transport sends anything more to it
        for (Connection& c : connections)
            if (c.used && c.refused && t0 >= c.close_at && transport.connected(c.index)) {
                c.close_at = std::numeric_limits<std::int64_t>::max();
                transport.disconnect(c.index, net::DisconnectReason::VersionMismatch);
            }
        if (any_held) release_held();
        transport.update(t0);
        drain();
        const std::int64_t p0 = platform::monotonic_ns();
        parse_ahead();
        stats.parse_ns = static_cast<double>(platform::monotonic_ns() - p0);
        net::Event e;
        for (const Drained& d : drained) {
            e = net::Event{};
            e.kind = d.kind;
            e.client = d.client;
            e.channel = d.channel;
            e.data = std::span<const std::uint8_t>(drained_bytes.data() + d.at, d.size);
            e.reason = d.reason;
            e.game_code = d.game_code;
            e.client_id = d.client_id;
            dispatch(e, d.parsed >= 0 ? &parsed[static_cast<std::size_t>(d.parsed)] : nullptr);
            // what a disconnect in it queued comes next, where the transport's poll would have handed it
            while (transport.events_pending() && transport.poll(e)) dispatch(e, nullptr);
        }
        protection->tick(tick.value);
        stats.in_game = stats.out_of_sending = 0;
        const std::int64_t version_by = now_or(clock) - static_cast<std::int64_t>(config.version_seconds * 1e9);
        for (Connection& c : connections) {
            if (!c.used || !world.alive(c.entity)) continue;
            if (!c.version_ok && !c.refused && c.connected_ns < version_by && transport.connected(c.index)) {
                core::emit(core::Severity::Warning, "replication", "connection " + std::to_string(c.id) + " sent no protocol version in time: disconnected");
                transport.disconnect(c.index, net::DisconnectReason::ProtocolError);
                continue;
            }
            show_standing(c);
            const bool admitted = !c.notice_until.valid() && c.version_ok && protection->ready(static_cast<std::uint32_t>(c.id));
            if (!c.let_in && admitted && !admission_open(c)) {
                c.let_in = true;
                transport.admit(c.index);
            }
            if (c.in_game_requested && admitted && config.auto_in_game && !world.has<NetInGame>(c.entity)) world.add(c.entity, ecs::type_id<NetInGame>());
            c.in_game = admitted && world.has<NetInGame>(c.entity) && (!config.require_approval || world.has<NetApproved>(c.entity));
            if (c.in_game) ++stats.in_game;
            if (c.silenced) ++stats.out_of_sending;
            // the client's view lag on what its inputs drive, for lag compensation
            if (const NetCommandTarget* t = world.get_read<NetCommandTarget>(c.entity); t != nullptr && t->target.id != 0) {
                const ecs::Entity target = ecs::Entity::from_id(t->target.id);
                if (NetInterpolationDelay* d = world.get<NetInterpolationDelay>(target)) d->ticks = c.interp_delay;
            }
            for (const std::uint32_t slot : c.owned)
                if (slot < ghosts.size() && ghosts[slot].live && ghosts[slot].auto_target)
                    if (NetInterpolationDelay* d = world.get<NetInterpolationDelay>(ghosts[slot].entity)) d->ticks = c.interp_delay;
        }
        start_arrived();
        apply_inputs();
        for (Connection& c : connections) {
            if (!c.used || !c.newest_input.valid()) continue;
            const std::int32_t margin = c.newest_input.since(tick);
            c.margin_low = c.margin_taken ? std::min(c.margin_low, margin) : margin;
            c.margin_taken = true;
        }
        NetTime* time = world.get<NetTime>(singleton);
        time->server_tick = tick;
        time->server_tick_fraction = 1;
        relevancy = world.get_read<NetRelevancy>(singleton)->mode;
        stats.receive_ns = static_cast<double>(platform::monotonic_ns() - cost0);
    }

    // --- capture ------------------------------------------------------------------------------

    std::uint32_t new_slot() {
        if (!free_slots.empty()) {
            const std::uint32_t s = free_slots.back();
            free_slots.pop_back();
            return s;
        }
        ghosts.emplace_back();
        for (Connection& c : connections)
            if (c.used) c.ghosts.resize(ghosts.size());
        return static_cast<std::uint32_t>(ghosts.size() - 1);
    }

    // a mode the type does not support falls back to its default
    [[nodiscard]] static NetGhostMode allowed_mode(const GhostType& t, NetGhostMode m) noexcept {
        return ((t.config.supported_modes >> static_cast<unsigned>(m)) & 1u) != 0 ? m : t.config.mode;
    }

    GhostType* type_of(ecs::Entity e, std::uint64_t hash) {
        if (GhostType* t = types.find(hash)) return t;
        std::vector<ecs::TypeId> all;
        entity_components(world, e, all);
        std::vector<std::uint64_t> replicated;
        replicated_components(all, replicated);
        return types.adhoc(std::move(replicated));
    }

    void capture_version(Ghost& g, bool enabled, auto read) {
        scratch.clear();
        // a carrier's pose carries every client's prediction: a millimetre of its grid is 0.03 m/s of a rider at 30 Hz
        const bool exact = g.mode == NetGhostMode::Predicted || g.carrier;
        read(exact ? Capture::Replay : Capture::Grid, &non_finite.lanes);
        if (!non_finite.lanes.empty()) non_finite.tell(g.entity, "server", stats.non_finite_sent);
        std::uint32_t owner_offset = 0;
        if (!exact && g.mode == NetGhostMode::OwnerPredicted && g.owner != 0 && g.type->predicted_grid) {
            owner_offset = static_cast<std::uint32_t>(scratch.size());
            read(Capture::Replay, nullptr);
        }
        if (g.count != 0 && g.latest().layout != g.type->layout) g.count = 0;
        const bool changed = g.count == 0 || enabled != g.enabled || g.latest().owner_offset != owner_offset ||
                             !ghost_equal(*g.type, g.latest().image.data(), scratch.data());
        if (!changed && (owner_offset == 0 || ghost_equal(*g.type, g.latest().data(Audience::Owner), scratch.data() + owner_offset))) return;
        g.enabled = enabled;
        g.placed = image_world_position(*g.type, scratch.data(), g.world_position);
        g.position = {static_cast<float>(g.world_position.x), static_cast<float>(g.world_position.y), static_cast<float>(g.world_position.z)};
        g.push(tick, scratch, owner_offset, changed);
    }

    // A ghost is a root to its clients: one parented on the server goes out where its parent carries it.
    void follow_parents() {
        carried_query->each_chunk([&](ecs::ChunkView& v) {
            for (std::uint32_t row = 0; row < v.count; ++row) {
                const ecs::Entity e = v.entities()[row];
                scene::WorldPosition at;
                if (!scene::carried_place(world, e, at)) continue;
                if (std::memcmp(world.get_read<scene::WorldPosition>(e), &at, sizeof at) != 0) *world.get<scene::WorldPosition>(e) = at;
            }
        });
    }

    // A body's new owner ends the input of every other connection for it: a neutral one stands in.
    void end_streams() {
        for (auto& [key, s] : inputs) {
            if (s.connection == 0 || s.ended) continue;
            const auto at = slot_of_entity.find(s.entity.id());
            if (at == slot_of_entity.end() || ghosts[at->second].handed != epoch || ghosts[at->second].owner == s.connection) continue;
            s.ended = true;
            s.history.clear();
        }
    }

    // Whether a client knows a body's present life there and its owner; what it sent before counts its presses from an earlier hold.
    [[nodiscard]] bool knows(const Connection& c, ecs::Entity body, std::uint32_t& life) const {
        life = 0;
        const auto at = slot_of_entity.find(body.id());
        if (at == slot_of_entity.end() || at->second >= c.ghosts.size() || c.ghosts[at->second].id != ghosts[at->second].id) return true;
        const ClientGhost& cg = c.ghosts[at->second];
        life = cg.life;
        return cg.state == kNone || (cg.state == kLive && cg.role == ghosts[at->second].role);
    }

    void capture() {
        JAGE_PROFILE_ZONE("net.repl.server.capture", "net");
        follow_parents();
        ++epoch;
        for (const auto& t : types.all()) {
            t->refresh();
            t->ghosts = 0;
        }
        std::vector<ecs::Entity>& fresh = fresh_scratch;
        fresh.clear();
        std::uint32_t moving_grounds = 0;
        bool handed = false;
        const auto slot_at = [&](std::uint64_t entity) {
            const auto it = entity != 0 ? slot_of_entity.find(entity) : slot_of_entity.end();
            return it == slot_of_entity.end() ? kNoSlot : it->second;
        };
        const void* ptrs[kMaxGhostComponents];
        ghost_query->each_chunk([&](ecs::ChunkView& v) {
            const std::span<const ecs::Entity> ents = v.entities();
            const std::span<const NetGhost> gs = v.get_read<NetGhost>();
            // a toggle stamps no column: the chunk's enable version counts as a change
            bool changed = v.enabled_version() >= last_capture_tick;
            for (const ecs::Archetype::Column& col : v.archetype->columns())
                if (v.change_version(col.type) >= last_capture_tick) { changed = true; break; }
            const auto* owners = static_cast<const NetOwner*>(v.column_read(ecs::type_id<NetOwner>()));
            const auto* importances = static_cast<const NetImportance*>(v.column_read(ecs::type_id<NetImportance>()));
            const bool always = v.column_read(ecs::type_id<NetAlwaysRelevant>()) != nullptr;
            const auto* radii = static_cast<const NetRelevanceRadius*>(v.column_read(ecs::type_id<NetRelevanceRadius>()));
            const bool carrier = v.column_read(ecs::type_id<NetCarrier>()) != nullptr;
            if (carrier) moving_grounds += v.count;
            const auto* motors = carrier_ghosts == 0 ? nullptr : static_cast<const physics::CharacterMotor*>(v.column_read(ecs::type_id<physics::CharacterMotor>()));
            const bool rests = v.column_read(ecs::type_id<NetExtrapolation>()) != nullptr;
            const auto* autos = static_cast<const NetAutoCommandTarget*>(v.column_read(ecs::type_id<NetAutoCommandTarget>()));
            for (std::uint32_t row = 0; row < v.count; ++row) {
                const ecs::Entity e = ents[row];
                std::uint32_t slot = 0;
                bool is_new = false;
                if (gs[row].id == 0) {
                    fresh.push_back(e);
                    continue;
                }
                const auto it = slot_of_entity.find(e.id());
                if (it == slot_of_entity.end()) { fresh.push_back(e); continue; }
                slot = it->second;
                Ghost& g = ghosts[slot];
                g.seen = epoch;
                const std::int32_t owner = owners != nullptr ? owners[row].connection : 0;
                const NetGhostMode mode = allowed_mode(*g.type, gs[row].mode);
                if ((owner != g.owner || mode != g.mode) && !g.travels) ++g.role;
                if (owner != g.owner) {
                    ++g.hands;
                    g.handed = epoch;
                    handed = true;
                }
                g.owner = owner;
                g.mode = mode;
                g.importance = (importances != nullptr ? importances[row].value : 1.0f) * g.type->config.importance;
                g.always = always || g.type->config.always_relevant;
                g.has_entity_radius = radii != nullptr;
                if (radii != nullptr) g.entity_radius = radii[row];
                g.carrier = carrier;
                g.rides = motors != nullptr ? slot_at(motors[row].ground.id != 0 ? motors[row].ground.id : motors[row].carrier.id) : kNoSlot;
                g.rests = rests;
                g.auto_target = autos != nullptr && autos[row].enabled;
                ++g.type->ghosts;
                if (!changed && !is_new && g.archetype == v.archetype) continue;
                g.archetype = v.archetype;
                std::uint64_t disabled = 0;
                for (std::uint32_t i = 0; i < g.type->count(); ++i) {
                    const auto* col = static_cast<const std::uint8_t*>(v.column_read(g.type->components[i]));
                    if ((g.type->enableable >> i & 1u) != 0 && col != nullptr && !v.component_enabled(row, g.type->components[i])) disabled |= std::uint64_t{1} << i;
                    const ecs::Archetype::Column* c = nullptr;
                    if (col != nullptr) {
                        const int ci = v.archetype->column_index(g.type->components[i]);
                        c = &v.archetype->columns()[static_cast<std::size_t>(ci)];
                    }
                    ptrs[i] = col != nullptr ? col + static_cast<std::size_t>(row) * c->size : nullptr;
                }
                const bool on = v.entity_enabled(row) || (!held.empty() && held.contains(e.id()));
                capture_version(g, on, [&](Capture form, std::vector<NonFiniteLane>* report) {
                    capture_ghost(*g.type, std::span<const void* const>(ptrs, g.type->count()), scratch, nullptr, disabled, report, form);
                });
            }
        });
        carrier_ghosts = moving_grounds;
        if (handed) end_streams();
        // ghosts seen for the first time: an id, a slot and their first version
        for (const ecs::Entity e : fresh) {
            NetGhost* gc = world.get<NetGhost>(e);
            if (gc == nullptr) continue;
            GhostType* gt = type_of(e, gc->type);
            if (refuse_transform_only(gt->hash, gt->name, world.has<ecs::Parent>(e), gt->transform >= 0, gt->world_position >= 0)) continue;
            const std::uint32_t slot = new_slot();
            Ghost& g = ghosts[slot];
            g = Ghost{};
            g.ring.resize(config.history);
            g.id = next_ghost++;
            g.entity = e;
            g.type = gt;
            g.archetype = world.archetype_of(e);
            g.live = true;
            g.seen = epoch;
            g.spawn_tick = tick;
            g.mode = allowed_mode(*g.type, gc->mode);
            if (const NetOwner* o = world.get_read<NetOwner>(e)) g.owner = o->connection;
            const NetImportance* imp = world.get_read<NetImportance>(e);
            g.importance = (imp != nullptr ? imp->value : 1.0f) * g.type->config.importance;
            g.always = world.has<NetAlwaysRelevant>(e) || g.type->config.always_relevant;
            if (const NetRelevanceRadius* rr = world.get_read<NetRelevanceRadius>(e)) {
                g.has_entity_radius = true;
                g.entity_radius = *rr;
            }
            g.carrier = world.has<NetCarrier>(e);
            g.rests = world.has<NetExtrapolation>(e);
            const NetAutoCommandTarget* at = world.get_read<NetAutoCommandTarget>(e);
            g.auto_target = at != nullptr && at->enabled;
            g.enabled = world.enabled(e) || held.contains(e.id());
            gc->id = g.id;
            gc->type = g.type->hash;
            gc->spawn_tick = tick;
            slot_of_entity[e.id()] = slot;
            slot_of_id[g.id] = slot;
            capture_version(g, g.enabled, [&](Capture form, std::vector<NonFiniteLane>* report) {
                capture_ghost(*g.type, world, e, scratch, nullptr, report, form);
            });
            if (!world.has<Simulated>(e) && !world.has<NetAwaitsCommand>(e)) world.add(e, ecs::type_id<Simulated>());
            ++g.type->ghosts;
            ++stats.spawns;
        }
        // ghosts gone: their entity was destroyed or lost NetGhost
        stats.ghosts = 0;
        stats.ghost_slots = ghosts.size();
        for (std::uint32_t slot = 0; slot < ghosts.size(); ++slot) {
            Ghost& g = ghosts[slot];
            if (g.id == 0) continue;
            if (g.live && g.seen != epoch) {
                g.live = false;
                slot_of_entity.erase(g.entity.id());
                held.erase(g.entity.id());
                ++stats.despawns;
            }
            if (g.live) ++stats.ghosts;
            if (!g.live && g.known_by == 0) {
                slot_of_id.erase(g.id);
                g = Ghost{};
                free_slots.push_back(slot);
            }
        }
        last_capture_tick = world.tick();
    }

    // --- send ---------------------------------------------------------------------------------

    // The body of a ghost on a baseline for an audience, encoded once per send by whichever connection needs it first.
    const BitWriter& body(std::uint32_t slot, std::uint32_t base_version, Audience audience, SendCounts& counts) {
        BodySlot& bs = *body_slots[slot];
        const std::unique_lock lock = stats.workers > 1 ? std::unique_lock(bs.busy) : std::unique_lock<std::mutex>();
        if (bs.send != send_serial) {
            bs.send = send_serial;
            bs.used = 0;
        }
        for (std::uint32_t i = 0; i < bs.used; ++i) {
            const SharedBody& b = *bs.bodies[i];
            if (b.base == base_version && b.audience == audience) {
                ++counts.shared_bodies;
                return b.bits;
            }
        }
        if (bs.used == bs.bodies.size()) bs.bodies.push_back(std::make_unique<SharedBody>());
        SharedBody& b = *bs.bodies[bs.used++];
        b.base = base_version;
        b.audience = audience;
        b.bits.clear();
        const Ghost& g = ghosts[slot];
        const Version* base = g.find(base_version);
        encode_ghost(*g.type, base != nullptr ? base->data(audience) : nullptr, g.latest().data(audience), b.bits, this, audience);
        ++counts.encoded_bodies;
        return b.bits;
    }

    // A connection that sees all has no focus: every distance is 0.
    void foci(Connection& c, bool sees_all, std::vector<schema::Vec3d>& out) {
        out.clear();
        if (sees_all) return;
        if (const NetFocus* f = world.get_read<NetFocus>(c.entity)) {
            out.push_back(f->position);
            return;
        }
        std::uint64_t target = 0;
        if (const NetCommandTarget* t = world.get_read<NetCommandTarget>(c.entity); t != nullptr && t->target.id != 0) {
            const ecs::Entity te = ecs::Entity::from_id(t->target.id);
            if (const scene::WorldPosition* wp = world.get_read<scene::WorldPosition>(te)) {
                out.push_back(wp->ecef);
                target = t->target.id;
            } else if (const scene::Transform* tr = world.get_read<scene::Transform>(te)) {
                out.push_back({static_cast<double>(tr->position.x), static_cast<double>(tr->position.y), static_cast<double>(tr->position.z)});
                target = t->target.id;
            }
        }
        for (const std::uint32_t slot : c.owned)
            if (ghosts[slot].placed && ghosts[slot].entity.id() != target) out.push_back(ghosts[slot].world_position);
    }

    [[nodiscard]] bool relevant(const Connection& c, const Ghost& g) const {
        if (relevancy == NetRelevancyMode::Disabled) return true;
        // the set adds to what is always relevant; it never takes such a ghost away
        if (g.always) return true;
        const bool in = relevancy_pairs.contains((static_cast<std::uint64_t>(static_cast<std::uint32_t>(c.id)) << 32) | static_cast<std::uint32_t>(g.id));
        return relevancy == NetRelevancyMode::SetIsRelevant ? in : !in;
    }

    // An entity's own radius goes before its type's; without one of the two the general radius holds.
    [[nodiscard]] Relevance own_relevance(const GhostType* type, const NetRelevanceRadius* entity) const noexcept {
        const double margin = config.enter_radius > 0 ? std::max(0.0, static_cast<double>(config.leave_radius) - static_cast<double>(config.enter_radius)) : 0.0;
        if (entity != nullptr && positive(entity->enter_radius) > 0) return relevance_of(entity->enter_radius, entity->leave_radius, entity->height_limit, margin);
        return type != nullptr ? relevance_of(type->config.enter_radius, type->config.leave_radius, type->config.height_limit, margin) : Relevance{};
    }

    void build_interest(Connection& c, bool sees_all, WorkerScratch& s) {
        JAGE_PROFILE_ZONE("net.repl.server.interest", "net");
        const std::uint64_t m = ++s.epoch;
        std::vector<std::uint32_t>& next = s.interest_next;
        std::vector<std::uint8_t>& next_far = s.interest_far;
        next.clear();
        next_far.clear();
        auto take = [&](std::uint32_t slot, bool far_only) {
            if (s.mark[slot] == m) return;
            s.mark[slot] = m;
            if (relevant(c, ghosts[slot])) {
                next.push_back(slot);
                next_far.push_back(far_only ? 1u : 0u);
            }
        };
        for (const std::uint32_t slot : c.owned) take(slot, false);
        for (const std::uint32_t slot : global) take(slot, false);
        const float enter = config.enter_radius;
        const float leave = config.leave_radius < enter ? enter : config.leave_radius;
        if (sees_all) {
            for (const InterestGhost& g : placed) take(g.slot, false);
        } else if (enter < 0) {
            for (const InterestGhost& g : placed)
                if (!ghosts[g.slot].own_radius) take(g.slot, false);
        } else {
            const double enter2 = static_cast<double>(enter) * static_cast<double>(enter);
            for (const schema::Vec3d& f : s.focus) {
                s.query_out.clear();
                interest.query_world(f, static_cast<double>(leave), s.query_out, s.query);
                for (const std::uint32_t slot : s.query_out) {
                    const Ghost& g = ghosts[slot];
                    if (g.own_radius) continue;
                    const double dx = g.world_position.x - f.x, dy = g.world_position.y - f.y, dz = g.world_position.z - f.z;
                    const bool inside = dx * dx + dy * dy + dz * dz <= enter2;
                    // hysteresis: a member stays until the leave radius, a newcomer joins at the enter radius
                    if (inside || (slot < c.ghosts.size() && c.ghosts[slot].interest && c.ghosts[slot].id == g.id)) take(slot, false);
                }
            }
        }
        if (!sees_all && !own_radius.empty()) {
            const scene::WorldSpace space = active_world_space();
            s.grounds.clear();
            for (const schema::Vec3d& f : s.focus) s.grounds.emplace_back(space, f);
            const double enter2 = static_cast<double>(enter) * static_cast<double>(enter), leave2 = static_cast<double>(leave) * static_cast<double>(leave);
            for (const OwnRadiusGhost& own : own_radius) {
                if (s.mark[own.slot] == m) continue;
                const Ghost& g = ghosts[own.slot];
                const ClientGhost* const held_by = own.slot < c.ghosts.size() ? &c.ghosts[own.slot] : nullptr;
                const bool had = held_by != nullptr && held_by->interest && held_by->id == g.id;
                const double radius = had ? own.reach.leave : own.reach.enter, height = had ? own.reach.leave_height : own.reach.height;
                const double general2 = had && !held_by->far_only ? leave2 : enter2;
                bool in = false, near = enter < 0;
                for (const Ground& f : s.grounds) {
                    in = in || f.reaches(g.world_position, radius, height);
                    const double dx = g.world_position.x - f.at.x, dy = g.world_position.y - f.at.y, dz = g.world_position.z - f.at.z;
                    near = near || dx * dx + dy * dy + dz * dz <= general2;
                }
                if (in) take(own.slot, !near);
            }
        }
        for (const std::uint32_t slot : c.interest)
            if (slot < c.ghosts.size()) {
                c.ghosts[slot].interest = false;
                c.ghosts[slot].far_only = false;
            }
        for (std::size_t i = 0; i < next.size(); ++i) {
            c.ghosts[next[i]].interest = true;
            c.ghosts[next[i]].far_only = next_far[i] != 0;
        }
        c.interest.swap(next);
    }

    // One connection's interest set and snapshot into its own buffer; it writes only its connection and `s`, and reads the rest.
    void build_snapshot(Connection& c, WorkerScratch& s) {
        const std::int64_t i0 = platform::monotonic_ns();
        const bool sees_all = world.has<NetSeesAll>(c.entity);
        if (c.in_game && !c.silenced) {
            foci(c, sees_all, s.focus);
            build_interest(c, sees_all, s);
        } else {
            for (const std::uint32_t slot : c.interest) c.ghosts[slot].interest = false;
            c.interest.clear();
            s.focus.clear();
        }
        const std::int64_t e0 = platform::monotonic_ns();
        s.counts.sets_ns += static_cast<double>(e0 - i0);
        c.built = false;
        c.out.clear();
        encode_snapshot(c, s, sees_all);
        s.counts.encode_ns += static_cast<double>(platform::monotonic_ns() - e0);
    }

    void encode_snapshot(Connection& c, WorkerScratch& s, bool sees_all) {
        JAGE_PROFILE_ZONE("net.repl.server.encode", "net");
        const std::vector<schema::Vec3d>& focus = s.focus;
        // ghosts the connection knows that left its interest or the world; acknowledged despawns leave the list
        std::size_t kept = 0;
        for (const std::uint32_t slot : c.known) {
            ClientGhost& cg = c.ghosts[slot];
            if (cg.state == kNone) {
                cg.listed = false;
                continue;
            }
            c.known[kept++] = slot;
            if (cg.state == kDespawning) continue;
            const Ghost& g = ghosts[slot];
            if (cg.id != g.id || !g.live || !cg.interest) cg.state = kDespawning;
        }
        s.counts.slot_visits += c.known.size();
        c.known.resize(kept);
        if (!c.in_game && kept == 0 && c.stale.empty()) return;
        const std::size_t transport_budget = c.budget;
        if (transport_budget == 0) return;
        std::unordered_map<std::int32_t, float>& pair_weights = s.pair_weights;
        pair_weights.clear();
        if (const NetConnectionPriority* prio = world.get_read<NetConnectionPriority>(c.entity)) {
            for (const NetPriorityEntry& e : prio->entries)
                if (e.ghost > 0 && std::isfinite(e.weight) && e.weight >= 0.0f) pair_weights[e.ghost] = std::min(e.weight, kMostWeight);
        }
        std::vector<Candidate>& candidates = s.candidates;
        candidates.clear();
        bool carriers = false, distant = false;
        for (const std::uint32_t slot : c.interest) {
            const Ghost& g = ghosts[slot];
            ClientGhost& cg = c.ghosts[slot];
            if (!c.stale.empty() && std::binary_search(c.stale.begin(), c.stale.end(), g.id)) continue;  // its old self must leave first
            if (cg.id != g.id) {
                if (cg.state == kDespawning) continue;  // the slot's old ghost must leave first
                const bool far = cg.far_only;
                cg = ClientGhost{g.id, kNone, 0, {}, 0, true};
                cg.far_only = far;
            }
            if (cg.state == kDespawning) continue;
            const bool spawn = cg.state == kNone || cg.state == kSpawning;
            // a body on its way to another server: its owner predicts on, the state it waits in takes nothing back
            const auto waits = held.empty() ? held.end() : held.find(g.entity.id());
            cg.away = waits != held.end() && waits->second.valid() && tick.newer_than(waits->second) && (cg.away || (g.owner != 0 && g.owner == c.id));
            if (cg.away && !spawn) continue;
            // the owner and the others may receive different fields: each its own bodies
            const bool owner = g.owner != 0 && g.owner == c.id && (g.type->scoped || g.latest().owner_offset != 0);
            const Audience audience = owner ? Audience::Owner : Audience::Other;
            const auto version = g.version_for(audience);
            const bool resting = g.rests && !spawn && cg.sent_version == version && !(cg.rest_version == version && cg.rest_acks >= 2);
            if (!spawn && !resting && version == cg.acked_version && cg.acked_audience == audience && cg.role == g.role) continue;
            float d = 0;
            if (g.placed && !focus.empty()) {
                double best = std::numeric_limits<double>::infinity();
                for (const schema::Vec3d& f : focus) {
                    const double dx = g.world_position.x - f.x, dy = g.world_position.y - f.y, dz = g.world_position.z - f.z;
                    best = std::min(best, dx * dx + dy * dy + dz * dz);
                }
                d = static_cast<float>(std::sqrt(best));
            }
            // a ring: a far ghost waits for its interval, an always-relevant one, a carrier or a connection that sees all never does
            if (!spawn && !resting && !g.always && !g.carrier && !sees_all && cg.sent_tick.valid()) {
                const std::uint32_t interval = ring_interval(d);
                if (interval > 1 && tick.since(cg.sent_tick) < static_cast<std::int32_t>(interval)) continue;
            }
            float weight = std::min(kMostWeight, g.importance);
            if (!pair_weights.empty()) {
                if (const auto it = pair_weights.find(g.id); it != pair_weights.end()) weight *= it->second;
            }
            if (!spawn && g.owner != 0 && g.owner == c.id) weight *= config.owned_priority;
            cg.priority += weight / (1.0f + d * config.distance_priority) * (spawn ? 2.0f : 1.0f);
            const bool beside = d <= config.carrier_radius && !cg.far_only;
            candidates.push_back(Candidate{cg.priority, slot, spawn, audience, resting, g.carrier, g.carrier && beside, false, cg.far_only});
            carriers = carriers || g.carrier;
            distant = distant || (g.carrier && !beside);
        }
        if (distant) {
            s.ridden.clear();
            for (const std::uint32_t slot : c.interest)
                if (ghosts[slot].rides != kNoSlot) s.ridden.push_back(ghosts[slot].rides);
            std::sort(s.ridden.begin(), s.ridden.end());
            for (Candidate& cand : candidates)
                if (cand.carrier && !cand.first) cand.first = std::binary_search(s.ridden.begin(), s.ridden.end(), cand.slot);
        }
        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
            if (a.far_only != b.far_only) return b.far_only;
            return a.priority != b.priority ? a.priority > b.priority : a.slot < b.slot;
        });
        const std::size_t cap_bytes = config.snapshot_bytes > c.snapshot_debt ? config.snapshot_bytes - c.snapshot_debt : 0;
        const std::size_t budget_bytes = std::min<std::size_t>(cap_bytes, transport_budget);
        const std::size_t budget = budget_bytes * 8;
        const std::size_t datagram_bytes = std::max<std::size_t>(config.snapshot_bytes, net::kFragmentBytes);
        const std::size_t solo_budget = std::min<std::size_t>(datagram_bytes, transport_budget) * 8;
        Sent& record = c.sent[tick.value % kSentRing];
        record.tick = tick;
        record.acked = false;
        record.items.clear();
        BitWriter& head = s.head;
        BitWriter& spawns = s.spawns;
        BitWriter& despawns = s.despawns;
        BitWriter& updates = s.updates;
        head.clear();
        spawns.clear();
        despawns.clear();
        updates.clear();
        head.write(static_cast<std::uint8_t>(Msg::Snapshot), 8);
        head.varint(tick.value);
        head.varint(timeline);
        head.varint(c.newest_input.value);
        head.svarint(static_cast<std::int64_t>(jage::core::saturate_cast<long>(std::round(c.slack * 16))));
        // an update record on the baseline of the newest acknowledged snapshot, enabled, says so in one bit
        const std::uint32_t common = c.newest_acked.valid() ? static_cast<std::uint32_t>(tick.since(c.newest_acked)) : 0u;
        head.varint(common);
        head.varint(layer_states.size());
        for (const std::uint8_t l : layer_states) head.write(l, 2);
        std::size_t used = head.bits() + 3 * 16;
        const std::size_t empty = used;
        // despawns first: a few bits each, and a slot is reused only after its ghost left every connection
        std::vector<Chosen>& chosen = s.chosen;
        chosen.clear();
        for (const std::uint32_t slot : c.known) {
            const ClientGhost& cg = c.ghosts[slot];
            if (cg.state != kDespawning) continue;
            chosen.push_back(Chosen{cg.id, slot, 0, nullptr, false});
            used += 12;
        }
        // of what the client holds from before it was out of sending, as many as half a packet takes
        const std::size_t stale_room = std::max<std::size_t>(16, transport_budget * 8 / 24);
        for (std::size_t i = 0; i < c.stale.size() && i < stale_room; ++i) {
            chosen.push_back(Chosen{c.stale[i], kNoSlot, 0, nullptr, false});
            used += 12;
        }
        s.counts.slot_visits += c.known.size();
        std::sort(chosen.begin(), chosen.end(), [](const Chosen& a, const Chosen& b) { return a.id < b.id; });
        std::int32_t last = 0;
        for (const Chosen& d : chosen) {
            write_ids_delta(despawns, last, d.id);
            record.items.push_back(SentItem{d.slot, d.id, 0, kItemDespawn});
        }
        const auto n_despawn = static_cast<std::uint32_t>(chosen.size());
        // the budget picks by priority; the chosen ghosts go out in id order, so their ids cost a small difference each
        chosen.clear();
        struct Fit { const BitWriter* body = nullptr; std::uint32_t back = 0; bool keyframe = false; std::size_t cost = 0; };
        const auto fit = [&](const Candidate& cand) {
            const Ghost& g = ghosts[cand.slot];
            const ClientGhost& cg = c.ghosts[cand.slot];
            Fit f;
            f.keyframe = !cand.spawn && (g.find(cg.acked_version) == nullptr || tick.since(cg.acked_tick) > static_cast<std::int32_t>(config.keyframe_ticks) ||
                                         cg.acked_audience != cand.audience || cg.unacked >= config.keyframe_after_unacked);
            f.body = &body(cand.slot, cand.spawn || f.keyframe ? 0 : cg.acked_version, cand.audience, s.counts);
            f.back = f.keyframe ? 0u : static_cast<std::uint32_t>(tick.since(cg.acked_tick));
            const bool told = cg.role == g.role;
            const bool escape = !g.enabled || !told || f.back >= 15;
            f.cost = f.body->bits() + (cand.spawn ? 120 + (g.enabled ? 0 : 2) + (g.type->adhoc ? 64 * g.type->count() + 8 : 0)
                                                  : 17 + (g.enabled && told && f.back == common ? 0 : 4 + (escape ? 8 : 0)) + (told ? 0 : 50));
            return f;
        };
        const auto put = [&](Candidate& cand, const Fit& f) {
            const Ghost& g = ghosts[cand.slot];
            ClientGhost& cg = c.ghosts[cand.slot];
            cand.taken = true;
            used += f.cost;
            chosen.push_back(Chosen{g.id, cand.slot, f.back, f.body, cand.spawn, cand.audience});
            cg.unacked = f.keyframe ? 0 : cg.unacked + (cand.spawn ? 0u : 1u);
            if (f.keyframe) ++s.counts.keyframes;
            if (cand.resting) ++s.counts.rest_repeats;
        };
        const auto too_large = [&](const Fit& f) { return empty + f.cost > datagram_bytes * 8; };
        const auto alone = [&](const Candidate& cand, const Fit& f) { return (cand.spawn || f.keyframe) && empty + f.cost > config.snapshot_bytes * 8; };
        // a spawn or keyframe above snapshot_bytes goes alone once it is first in line and the last one is paid for; decided before the
        // carriers, for beside a moving one something else is always chosen
        const Candidate* first = nullptr;
        Fit first_fit;
        bool solo = false;
        for (Candidate& cand : candidates) {
            const Fit f = fit(cand);
            if (too_large(f)) {
                if (!ghosts[cand.slot].oversized_told) c.oversized.push_back(Oversized{cand.slot, f.cost, cand.spawn});
                cand.taken = true;  // no datagram holds it
                continue;
            }
            solo = alone(cand, f) && c.snapshot_debt == 0 && used + f.cost <= solo_budget;
            if (solo) put(cand, f);
            first = &cand;
            first_fit = f;
            break;
        }
        const auto take = [&](Candidate& cand, std::size_t limit) {
            const Fit f = &cand == first ? first_fit : fit(cand);
            if (too_large(f) && !ghosts[cand.slot].oversized_told) c.oversized.push_back(Oversized{cand.slot, f.cost, cand.spawn});
            if (too_large(f) || alone(cand, f) || used + f.cost > limit) return used + 32 <= limit;  // a smaller ghost may still fit
            put(cand, f);
            return true;
        };
        // a carrier left out stands still under its riders until its next state, so those that matter go first, and leave the others half
        if (carriers && !solo)
            for (Candidate& cand : candidates)
                if (cand.first && !cand.taken && !take(cand, budget / 2)) break;
        for (Candidate& cand : candidates)
            if (!solo && !cand.taken && !take(cand, budget)) break;
        std::sort(chosen.begin(), chosen.end(), [](const Chosen& a, const Chosen& b) { return a.spawn != b.spawn ? a.spawn : a.id < b.id; });
        std::uint32_t n_spawn = 0, n_update = 0;
        std::int32_t last_spawn = 0, last_update = 0;
        for (const Chosen& ch : chosen) {
            const Ghost& g = ghosts[ch.slot];
            ClientGhost& cg = c.ghosts[ch.slot];
            const BitWriter& bw = *ch.body;
            if (ch.spawn) {
                write_ids_delta(spawns, last_spawn, g.id);
                spawns.write(g.type->hash, 64);
                if (g.type->adhoc) {
                    spawns.varint(g.type->count());
                    for (const std::uint64_t t : g.type->components) spawns.write(t, 64);
                }
                spawns.svarint(g.owner);
                spawns.write(g.hands, 8);
                // mode 3 is no mode: a disabled ghost, its mode follows
                if (!g.enabled) spawns.write(3, 2);
                spawns.write(static_cast<std::uint8_t>(g.mode), 2);
                spawns.varint(g.spawn_tick.value);
                if (g.type->scoped) spawns.bit(ch.audience == Audience::Owner);
                spawns.append(bw);
                ++n_spawn;
            } else {
                write_ids_delta(updates, last_update, g.id);
                // the baseline in ticks back (0 a keyframe): a bit for the common one, a nibble below 15, else 15 and a varint with two flags
                const bool told = cg.role == g.role, plain = g.enabled && told;
                const bool same = plain && ch.back == common;
                updates.bit(same);
                if (!same && plain && ch.back < 15) {
                    updates.write(ch.back, 4);
                } else if (!same) {
                    updates.write(15, 4);
                    updates.varint(plain ? std::uint64_t{ch.back - 15} << 2 : std::uint64_t{ch.back} << 2 | (g.enabled ? 0u : 1u) | (told ? 0u : 2u));
                }
                if (!told) {
                    updates.svarint(g.owner);
                    updates.write(g.hands, 8);
                    updates.write(static_cast<std::uint8_t>(g.mode), 2);
                }
                if (g.type->scoped) updates.bit(ch.audience == Audience::Owner);
                updates.append(bw);
                ++n_update;
                ++s.counts.updates;
            }
            s.type_bytes[g.type->index] += (bw.bits() + 7) / 8;
            cg.priority = 0;
            cg.sent_tick = tick;
            cg.sent_version = g.version_for(ch.audience);
            if (cg.state == kNone) {
                cg.state = kSpawning;
                ++cg.life;
                s.known.push_back(ch.slot);
                if (!cg.listed) {
                    cg.listed = true;
                    c.known.push_back(ch.slot);
                }
            }
            record.items.push_back(SentItem{ch.slot, g.id, cg.sent_version, ch.spawn ? kItemSpawn : kItemUpdate, ch.audience, g.role});
        }
        head.varint(n_despawn);
        head.append(despawns);
        head.varint(n_spawn);
        head.append(spawns);
        head.varint(n_update);
        head.append(updates);
        head.copy_to(c.out);
        c.built = true;
    }

    void send_event_entities() {
        for (const std::uint64_t type : event_component_types()) {
            if ((event_component_routes(type) & kRouteToClients) == 0) continue;
            auto& q = event_queries[type];
            if (q == nullptr) q = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{type, ecs::type_id<NetEventTarget>()}, {ecs::type_id<NetEventSource>()}, {}, {}, false});
            std::vector<ecs::Entity>& sent = event_sent;
            sent.clear();
            q->each_chunk([&](ecs::ChunkView& v) {
                const auto* values = static_cast<const std::uint8_t*>(v.column_read(type));
                const std::span<const NetEventTarget> targets = v.get_read<NetEventTarget>();
                const schema::Type* t = schema::find_type(type);
                for (std::uint32_t row = 0; row < v.count; ++row) {
                    send_event_value(type, values + static_cast<std::size_t>(row) * t->size, ecs::Entity::from_id(targets[row].connection.id), true, false);
                    sent.push_back(v.entities()[row]);
                }
            });
            for (const ecs::Entity e : sent) world.destroy(e);
        }
    }

    bool send_event_value(std::uint64_t type, const void* value, ecs::Entity target, bool reliable, bool typed) {
        const Program* p = full_program(type);
        const schema::Type* t = schema::find_type(type);
        if (p == nullptr || t == nullptr) return false;
        if (typed) {
            if (!t->is_event || (t->route != schema::EventRoute::ServerToClients && t->route != schema::EventRoute::ServerToOwner)) return false;
            if (t->route == schema::EventRoute::ServerToOwner && target.id() == 0) return false;
        }
        scratch.clear();
        replication::capture(*p, value, scratch, nullptr, &non_finite.lanes);
        if (!non_finite.lanes.empty()) non_finite.tell(target, "server", stats.non_finite_sent);
        BitWriter& w = event_writer;
        w.clear();
        w.write(static_cast<std::uint8_t>(Msg::Event), 8);
        w.write(type, 64);
        encode(*p, nullptr, scratch.data(), w, this);
        const std::uint8_t channel = reliable ? kChannelReliable : kChannelUnreliable;
        if (target.id() != 0) {
            Connection* c = connection_by_entity(target);
            if (c == nullptr) return false;
            if (type == ecs::type_id<AuthorityNotice>()) {
                c->notice_until = tick_at(tick.value + sim.clock().base_hz * 5 / 2);
                drop_held(*c);
            }
            send_bytes(c->index, channel, w);
            ++stats.events_sent;
            return true;
        }
        for (Connection& c : connections)
            if (c.used && c.welcomed) {
                send_bytes(c.index, channel, w);
                ++stats.events_sent;
            }
        return true;
    }

    // every enabled ghost's root pose and shape by slot, for the rewinds of the next ticks
    void record_lag() {
        JAGE_PROFILE_ZONE("replication.lag.record", "net");
        const std::int64_t l0 = platform::monotonic_ns();
        const scene::WorldSpace sp = active_world_space();
        lag.set_world_space(sp);
        lag.begin(tick, static_cast<std::uint32_t>(ghosts.size()));
        const Program* wp_prog = nullptr;
        float gap = 0;
        for (std::uint32_t slot = 0; slot < ghosts.size(); ++slot) {
            const Ghost& g = ghosts[slot];
            if (!g.live || !world.enabled(g.entity)) continue;
            const scene::WorldPosition* wp = world.get_read<scene::WorldPosition>(g.entity);
            const scene::Transform* tr = world.get_read<scene::Transform>(g.entity);
            if (wp == nullptr && tr == nullptr) continue;
            const NetHitRig* rig = world.get_read<NetHitRig>(g.entity);
            const NetHitShape* shape = world.get_read<NetHitShape>(g.entity);
            const float scale = tr != nullptr ? std::max({std::fabs(tr->scale.x), std::fabs(tr->scale.y), std::fabs(tr->scale.z)}) : 1.0f;
            if (wp != nullptr) {
                schema::Vec3d pos = wp->ecef;
                schema::Quatd rot = wp->rotation;
                if (g.count != 0 && g.latest().tick == tick && g.type->world_position >= 0) {
                    (void)image_world_pose(*g.type, g.latest().image.data(), pos, rot);
                } else {
                    if (wp_prog == nullptr) wp_prog = replicated_program(core::fnv1a64("WorldPosition"));
                    if (wp_prog != nullptr) {
                        lag_wp_scratch.clear();
                        replication::capture(*wp_prog, wp, lag_wp_scratch);
                        std::memcpy(&pos, lag_wp_scratch.data() + offsetof(scene::WorldPosition, ecef), sizeof pos);
                        std::memcpy(&rot, lag_wp_scratch.data() + offsetof(scene::WorldPosition, rotation), sizeof rot);
                    }
                }
                lag.add_world(slot, g.entity, g.id, pos, rot, scale, rig != nullptr ? rig->rig : 0, shape != nullptr ? *shape : NetHitShape{}, g.indexed);
                if (g.indexed) {
                    const double dx = pos.x - g.world_position.x, dy = pos.y - g.world_position.y, dz = pos.z - g.world_position.z;
                    gap = std::max(gap, static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz)));
                }
            } else {
                lag.add(slot, g.entity, g.id, tr->position, tr->rotation, scale, rig != nullptr ? rig->rig : 0, shape != nullptr ? *shape : NetHitShape{}, g.indexed);
                if (g.indexed) {
                    const float dx = tr->position.x - g.position.x, dy = tr->position.y - g.position.y, dz = tr->position.z - g.position.z;
                    gap = std::max(gap, std::sqrt(dx * dx + dy * dy + dz * dz));
                }
            }
        }
        lag.end();
        lag.set_index_gap(gap);
        stats.lag_ns = static_cast<double>(platform::monotonic_ns() - l0);
    }

    void send_promotions(Connection& c, std::span<const streaming::StaticPromotion> log) {
        if (c.promotions_sent >= log.size()) return;
        const auto batch = log.subspan(c.promotions_sent, std::min(kPromotionsPerMessage, log.size() - c.promotions_sent));
        BitWriter w;
        w.write(static_cast<std::uint8_t>(Msg::Promotions), 8);
        for (const auto& p : batch) { w.write(p.chunk, 32); w.write(p.stable, 64); }
        packet.clear();
        w.copy_to(packet);
        if (queue(c.index, kChannelReliable, packet) == net::SendResult::Queued) c.promotions_sent += batch.size();
    }

    // Every connection's set and snapshot, on the job workers when the pool has two or more.
    void build_snapshots() {
        const unsigned workers = pool_workers();
        prepare_scratch(workers, true);
        stats.workers = workers < 2 || active.size() < 2 ? 1u : workers;
        if (stats.workers == 1) {
            for (Connection* c : active) build_snapshot(*c, *worker_scratch[0]);
            return;
        }
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{"net.repl.server.snapshots", "net", active.size(), 0, [this](std::size_t begin, std::size_t end) {
                                                     WorkerScratch& s = scratch_here();
                                                     for (std::size_t i = begin; i < end; ++i) build_snapshot(*active[i], s);
                                                 },
                                                 &done});
        jobs::wait(done);
    }

    // The snapshots to the transport in slot order, and what the jobs deferred: the counts, the ghosts known, the oversize Warnings.
    void queue_snapshots(double& members, std::uint32_t& streamed) {
        const Connection* newest = nullptr;
        const std::size_t datagram_bytes = std::max<std::size_t>(config.snapshot_bytes, net::kFragmentBytes);
        for (Connection* c : active) {
            for (const Oversized& o : c->oversized) {
                Ghost& g = ghosts[o.slot];
                if (g.oversized_told) continue;
                g.oversized_told = true;
                core::emit(core::Severity::Warning, "replication",
                           "ghost " + std::to_string(g.id) + " (" + g.type->name + "): its " + (o.spawn ? "spawn" : "keyframe") + " record of " +
                               std::to_string((o.cost + 7) / 8) + " bytes fits no datagram of " + std::to_string(datagram_bytes) +
                               " bytes, so no client receives it");
            }
            c->oversized.clear();
            if (c->built) {
                (void)queue(c->index, kChannelSnapshot, c->out);
                const std::size_t sent_bytes = c->out.size();
                if (sent_bytes > config.snapshot_bytes) c->snapshot_debt += sent_bytes - config.snapshot_bytes;
                else {
                    const std::size_t credit = config.snapshot_bytes - sent_bytes;
                    c->snapshot_debt = c->snapshot_debt > credit ? c->snapshot_debt - credit : 0;
                }
                stats.snapshot_bytes += sent_bytes;
                ++stats.snapshots;
                ++c->snapshots;
                newest = c;
            }
            members += static_cast<double>(c->interest.size());
            ++streamed;
        }
        if (newest != nullptr) last_snapshot.assign(newest->out.begin(), newest->out.end());
        stats.sets_ns = stats.encode_ns = 0;
        const auto& all = types.all();
        for (std::size_t w = 0; w <= scratch_workers; ++w) {
            const WorkerScratch& s = *worker_scratch[w];
            stats.slot_visits += s.counts.slot_visits;
            stats.keyframes += s.counts.keyframes;
            stats.rest_repeats += s.counts.rest_repeats;
            stats.updates += s.counts.updates;
            stats.shared_bodies += s.counts.shared_bodies;
            stats.encoded_bodies += s.counts.encoded_bodies;
            stats.sets_ns += s.counts.sets_ns;
            stats.encode_ns += s.counts.encode_ns;
            for (const std::uint32_t slot : s.known) ++ghosts[slot].known_by;
            for (std::size_t t = 0; t < s.type_bytes.size() && t < all.size(); ++t) {
                all[t]->bytes += s.type_bytes[t];
                all[t]->window_bytes += s.type_bytes[t];
            }
        }
    }

    void send() {
        const std::int64_t t0 = platform::monotonic_ns();
        ++stats.ticks;
        protection->forward(authority->this_tick());
        interest.use_geodetic(active_world_space() == scene::WorldSpace::Geodetic);
        interest.use_frame(scene::GridFrame(world));
        send_event_entities();
        if (next_send.valid() ? !next_send.newer_than(tick) : (tick.value - 1) % send_period == 0) {
            last_send = tick;
            next_send = tick_at(tick.value + send_period);
            const std::int64_t c0 = platform::monotonic_ns();
            capture();
            const std::int64_t c1 = platform::monotonic_ns();
            stats.capture_ns = static_cast<double>(c1 - c0);
            // interest inputs: placed ghosts, the global ones, each connection's owned ghosts
            placed.clear();
            global.clear();
            own_radius.clear();
            for (Connection& c : connections) c.owned.clear();
            for (std::uint32_t slot = 0; slot < ghosts.size(); ++slot) {
                Ghost& g = ghosts[slot];
                g.indexed = g.live && g.placed && !g.always;
                g.own_radius = false;
                if (!g.live) continue;
                if (g.indexed) {
                    placed.push_back(InterestGhost{slot, g.position, true, g.world_position, g.type->world_position >= 0});
                    const Relevance r = own_relevance(g.type, g.has_entity_radius ? &g.entity_radius : nullptr);
                    g.own_radius = r.enter > 0;
                    if (g.own_radius) own_radius.push_back(OwnRadiusGhost{slot, r});
                } else {
                    global.push_back(slot);
                }
                if (g.owner != 0)
                    if (Connection* c = connection_by_id(g.owner)) {
                        c->owned.push_back(slot);
                        c->rights[g.id] = {g.entity, {}, false};
                    }
            }
            interest.rebuild(placed);
            lag.use_index(&interest, tick);
            const std::int64_t c2 = platform::monotonic_ns();
            stats.index_ns = static_cast<double>(c2 - c1);
            ++send_serial;
            while (body_slots.size() < ghosts.size()) body_slots.push_back(std::make_unique<BodySlot>());
            // the transport is the main thread's: each connection's calls before the jobs, in slot order, its snapshot after them
            const auto* residency = streaming::residency_of(world, residency_lookup);
            // a tick counts its own time, and no more than a real one's at a time scale above 1: a host that stood counted nothing
            sending_seconds += std::max(0.0, static_cast<double>(tick.since(sending_tick.valid() ? sending_tick : tick))) / (sim.clock().base_hz * std::max(1.0, sim.time_scale()));
            sending_tick = tick;
            active.clear();
            for (Connection& c : connections) {
                if (!c.used || !(c.in_game || leaving(c))) {
                    c.ack_moved = -1;
                    continue;
                }
                if (unheard(c)) continue;
                c.ghosts.resize(ghosts.size());
                if (residency != nullptr && c.in_game) send_promotions(c, residency->promotions());
                transport.reserve_snapshot(c.index, kChannelSnapshot, config.snapshot_bytes, sim.clock().base_hz / send_period);
                c.budget = transport.send_budget(c.index);
                active.push_back(&c);
            }
            const std::int64_t c3 = platform::monotonic_ns();
            build_snapshots();
            const std::int64_t c4 = platform::monotonic_ns();
            double members = 0;
            std::uint32_t streamed = 0;
            queue_snapshots(members, streamed);
            const std::int64_t c5 = platform::monotonic_ns();
            stats.build_ns = static_cast<double>(c4 - c3);
            stats.queue_ns = static_cast<double>((c3 - c2) + (c5 - c4));
            stats.interest_ns = stats.index_ns + stats.sets_ns;
            stats.interest_mean = streamed == 0 ? 0 : members / streamed;
            stats.snapshot_ns = static_cast<double>(c5 - c1);
            core::counter("net.repl.ghosts", "net", static_cast<std::int64_t>(stats.ghosts));
            core::counter("net.repl.interest", "net", static_cast<std::int64_t>(stats.interest_mean));
            for (const auto& t : types.all()) core::counter(t->counter, "net", static_cast<std::int64_t>(t->window_bytes));
        }
        record_lag();
        transport.update(now_or(clock));
        // the per-type rates over the last second
        const std::int64_t now = now_or(clock);
        if (window_start == 0) window_start = now;
        if (now - window_start >= 1'000'000'000) {
            const double seconds = static_cast<double>(now - window_start) / 1e9;
            for (const auto& t : types.all()) {
                t->kbps = static_cast<double>(t->window_bytes) * 8 / 1000 / seconds;
                t->window_bytes = 0;
            }
            window_start = now;
        }
        stats.send_ns = static_cast<double>(platform::monotonic_ns() - t0);
        core::counter("net.repl.server.tick_ns", "net", static_cast<std::int64_t>(stats.send_ns + stats.receive_ns));
    }
};

namespace {
void server_receive(ecs::World&, const sim::Tick&, void* user) { static_cast<ServerReplication::Impl*>(user)->receive(); }
void server_send(ecs::World&, const sim::Tick&, void* user) { static_cast<ServerReplication::Impl*>(user)->send(); }
}  // namespace

ServerReplication::ServerReplication(ecs::World& world, sim::Simulation& simulation, net::Server& transport, ServerConfig config,
                                     std::function<std::int64_t()> clock)
    : impl_((scene::link_builtin_components(), std::make_unique<Impl>(world, simulation, transport, config, std::move(clock)))) {
    impl_->self = this;
    impl_->protection = std::make_unique<Protection>(this, nullptr);
    impl_->authority = std::make_unique<Authority>(*this, simulation.clock().base_hz);
    impl_->protection->start();
    sim::System a = sim::declared("net.authority.track");
    a.user = impl_->authority.get();
    a.main = [](ecs::World&, const sim::Tick&, void* u) { static_cast<Authority*>(u)->track(); static_cast<Authority*>(u)->audit(); };
    (void)simulation.add(std::move(a));
    sim::System r = sim::declared("net.server.receive");
    r.main = &server_receive;
    r.user = impl_.get();
    (void)simulation.add(std::move(r));
    sim::System s = sim::declared("net.server.send");
    s.main = &server_send;
    s.user = impl_.get();
    (void)simulation.add(std::move(s));
    bind_world(world, this, nullptr);
}

Authority& ServerReplication::authority() noexcept { return *impl_->authority; }
Protection& ServerReplication::protection() noexcept { return *impl_->protection; }
ServerReplication::~ServerReplication() { impl_->protection->stop(); unbind_world(impl_->world_id); }

ecs::World& ServerReplication::world() noexcept { return impl_->world; }
sim::Simulation& ServerReplication::simulation() noexcept { return impl_->sim; }
net::Server& ServerReplication::transport() noexcept { return impl_->transport; }
void ServerReplication::set_voice_relay(bool enabled) noexcept { impl_->voice_relay = enabled; }

bool ServerReplication::set_voice_route(std::int32_t speaker, std::int32_t listener, bool enabled) {
    auto* from = impl_->connection_by_id(speaker);
    if (!from || listener == speaker || !impl_->connection_by_id(listener)) return false;
    if (!enabled) from->voice_routes[listener] = VoiceRoute::Blocked;
    else if (const auto it = from->voice_routes.find(listener); it != from->voice_routes.end()) it->second = VoiceRoute::Resuming;
    return true;
}
const ServerConfig& ServerReplication::config() const noexcept JAGE_LIFETIMEBOUND { return impl_->config; }
void ServerReplication::set_require_approval(bool on) noexcept { impl_->config.require_approval = on; }
NetTick ServerReplication::tick() const noexcept { return impl_->tick; }
void ServerReplication::set_session(std::uint64_t session) noexcept { impl_->set_session(session); }

bool ServerReplication::register_prefab(ecs::Entity prefab, const GhostConfig& config) {
    ecs::World& w = impl_->world;
    if (!w.alive(prefab) || config.name.empty() || ((config.supported_modes >> static_cast<unsigned>(config.mode)) & 1u) == 0) return false;
    if (has_nested_ghost(w, prefab, config.name)) return false;
    check_traversal_prefab(w, prefab, config.name);
    // the top bit marks an ad hoc type on the wire, so a registered name's hash never carries it
    const std::uint64_t hash = core::fnv1a64(config.name) & ~(std::uint64_t{1} << 63);
    if (impl_->refuse_transform_only(hash, config.name, w.has<ecs::Parent>(prefab), w.has<scene::Transform>(prefab), w.has<scene::WorldPosition>(prefab))) return false;
    if (!w.has<NetGhost>(prefab)) w.add(prefab, ecs::type_id<NetGhost>());
    if (!w.has<Simulated>(prefab)) w.add(prefab, ecs::type_id<Simulated>());
    if (!w.has<NetGhostPrefab>(prefab)) w.add(prefab, ecs::type_id<NetGhostPrefab>());
    NetGhost* g = w.get<NetGhost>(prefab);
    g->type = hash;
    g->mode = config.mode;
    w.get<NetGhostPrefab>(prefab)->type = hash;
    w.set_enabled(prefab, false);
    mark_prefab_descendants(w, prefab);
    std::vector<ecs::TypeId> all;
    entity_components(w, prefab, all);
    std::vector<std::uint64_t> replicated;
    replicated_components(all, replicated);
    GhostConfig resolved = config;
    if (const NetRelevanceRadius* own = w.get_read<NetRelevanceRadius>(prefab); own != nullptr && positive(resolved.enter_radius) <= 0) {
        resolved.enter_radius = own->enter_radius;
        resolved.leave_radius = own->leave_radius;
        resolved.height_limit = own->height_limit;
    }
    (void)impl_->types.add(hash, resolved.name, prefab, resolved, std::move(replicated), false);
    return true;
}

ecs::Entity ServerReplication::prefab(std::uint64_t type) const noexcept {
    const GhostType* t = impl_->types.find(type);
    return t != nullptr ? t->prefab : ecs::Entity{};
}

std::string_view ServerReplication::prefab_name(std::uint64_t type) const noexcept JAGE_LIFETIMEBOUND {
    const GhostType* t = impl_->types.find(type);
    if (t == nullptr || t->adhoc) return {};
    return t->name;
}

bool ServerReplication::in_own_radius(ecs::Entity ghost, const schema::Vec3d& place, double margin) const noexcept {
    const ecs::World& w = impl_->world;
    const NetGhost* const g = w.get_read<NetGhost>(ghost);
    schema::Vec3d at;
    if (g == nullptr || !scene::place_of(w, ghost, at)) return false;
    const Relevance r = impl_->own_relevance(impl_->types.find(g->type), w.get_read<NetRelevanceRadius>(ghost));
    return r.enter > 0 && Ground(impl_->active_world_space(), place).reaches(at, r.leave + margin, r.height > 0 ? r.leave_height + margin : 0);
}

ecs::Entity ServerReplication::spawn(std::uint64_t type, std::int32_t owner) {
    ecs::World& w = impl_->world;
    const GhostType* t = impl_->types.find(type);
    if (t == nullptr || !w.alive(t->prefab)) return {};
    const ecs::Entity e = ecs::instantiate_subtree(w, t->prefab);
    if (!e.valid()) return {};
    if (w.has<NetGhostPrefab>(e)) w.remove(e, ecs::type_id<NetGhostPrefab>());
    w.set_enabled(e, true);
    if (owner != 0) {
        if (!w.has<NetOwner>(e)) w.add(e, ecs::type_id<NetOwner>());
        w.get<NetOwner>(e)->connection = owner;
    }
    return e;
}

namespace {
struct NoPeerReferences final : EntityMap {
    std::uint64_t to_wire(std::uint64_t) const override { return 0; }
    std::uint64_t from_wire(std::uint64_t) const override { return 0; }
};
constexpr std::size_t kPeerBytes = 8192;

void omit_peer_owner(const GhostType& type, std::vector<std::uint8_t>& image) {
    for (std::uint32_t i = 0; i < type.count(); ++i) {
        if (type.components[i] != ecs::type_id<NetOwner>()) continue;
        const auto mask = image_mask(image.data()) & ~(std::uint64_t{1} << i);
        std::memcpy(image.data(), &mask, sizeof mask);
        return;
    }
}
}  // namespace

std::vector<std::uint8_t> ServerReplication::peer_snapshot(ecs::Entity e) const {
    const auto& w = impl_->world;
    const NetGhost* g = w.alive(e) && w.enabled(e) ? w.get_read<NetGhost>(e) : nullptr;
    const GhostType* t = g ? impl_->types.find(g->type) : nullptr;
    if (!t || t->adhoc || w.has<NetGhostPrefab>(e)) return {};
    std::vector<std::uint8_t> image, bytes;
    capture_ghost(*t, w, e, image);
    omit_peer_owner(*t, image);
    BitWriter writer;
    writer.write(t->hash, 64);
    const NoPeerReferences refs;
    encode_ghost(*t, nullptr, image.data(), writer, &refs, Audience::Other);
    if (writer.byte_size() <= kPeerBytes) writer.copy_to(bytes);
    return bytes;
}

ecs::Entity ServerReplication::peer_mirror(ecs::Entity previous, std::span<const std::uint8_t> bytes) {
    if (bytes.size() > kPeerBytes || bytes.size() <= 8) return {};
    BitReader reader(bytes);
    const GhostType* t = impl_->types.find(reader.read(64));
    std::vector<std::uint8_t> image;
    schema::Vec3 pos{};
    if (!t || t->adhoc || !decode_ghost(*t, nullptr, reader, image, Audience::Other) || reader.remaining() >= 8 ||
        !image_position(*t, image.data(), pos)) return {};
    auto& w = impl_->world;
    ecs::Entity e = previous;
    if (w.alive(e)) {
        const NetGhost* g = w.get_read<NetGhost>(e);
        const NetOwner* o = w.get_read<NetOwner>(e);
        if (!g || g->type != t->hash || w.enabled(e) || !impl_->held.contains(e.id()) || (o != nullptr && o->connection != 0)) return {};
    } else {
        e = w.create<NetGhost>();
        w.get<NetGhost>(e)->type = t->hash;
        w.set_enabled(e, false);
        hold(e, true);
    }
    omit_peer_owner(*t, image);
    const NoPeerReferences refs;
    restore_ghost(*t, image.data(), w, e, &refs, Audience::Other);
    // the owner is a connection of the other server
    if (w.has<NetOwner>(e)) w.get<NetOwner>(e)->connection = 0;
    return e;
}

ecs::Entity ServerReplication::ghost_entity(std::int32_t ghost_id) const noexcept {
    return ecs::Entity::from_id(impl_->from_wire(static_cast<std::uint64_t>(static_cast<std::uint32_t>(ghost_id))));
}

ecs::Entity ServerReplication::connection(std::int32_t id) const noexcept {
    const Connection* c = impl_->connection_by_id(id);
    return c != nullptr ? c->entity : ecs::Entity{};
}

bool ServerReplication::version_matched(ecs::Entity connection) const noexcept {
    for (const Connection& c : impl_->connections)
        if (c.used && c.entity == connection) return !c.notice_until.valid() && c.version_ok && impl_->protection->ready(static_cast<std::uint32_t>(c.id));
    return false;
}

bool ServerReplication::configure_before_listen(net::ServerConfig config, std::uint32_t max_events_per_tick) {
    if (!impl_->transport.configure_before_listen(std::move(config))) return false;
    impl_->connections.resize(impl_->transport.max_clients());
    impl_->config.max_events_per_tick = max_events_per_tick;
    return true;
}

void ServerReplication::set_held_limits(const HeldLimits& limits) noexcept { impl_->config.held = limits; }

void ServerReplication::drop_held(ecs::Entity connection) noexcept {
    for (Connection& c : impl_->connections)
        if (c.used && c.entity == connection) {
            impl_->drop_held(c);
            return;
        }
}

std::vector<ecs::Entity> ServerReplication::connections() const {
    std::vector<ecs::Entity> out;
    for (const Connection& c : impl_->connections)
        if (c.used) out.push_back(c.entity);
    return out;
}

std::span<const NetConnectionEvent> ServerReplication::connection_events() const noexcept JAGE_LIFETIMEBOUND { return impl_->connection_events; }

bool ServerReplication::connection_info(ecs::Entity connection, NetConnectionInfo& out) const {
    const Connection* c = impl_->connection_by_entity(connection);
    if (c == nullptr || !c->used) return false;
    out.id = c->id;
    out.newest_input = c->newest_input;
    out.newest_snapshot = c->newest_acked;
    out.snapshots = c->snapshots;
    out.transport = impl_->transport.connection_stats(c->index);
    return true;
}

net::Address ServerReplication::remote_address(ecs::Entity connection) const {
    const Connection* c = impl_->connection_by_entity(connection);
    return c != nullptr ? impl_->transport.client_remote(c->index) : net::Address{};
}

net::Address ServerReplication::slot_address(std::uint32_t slot) const {
    return slot < impl_->connections.size() && impl_->connections[slot].used ? impl_->transport.client_remote(slot) : net::Address{};
}

bool ServerReplication::send_event(std::uint64_t type, const void* value, ecs::Entity connection, bool reliable) {
    return impl_->send_event_value(type, value, connection, reliable, true);
}

std::span<const ReceivedEvent> ServerReplication::received() const noexcept JAGE_LIFETIMEBOUND { return impl_->received; }
void ServerReplication::set_relevancy_mode(NetRelevancyMode mode) noexcept {
    impl_->relevancy = mode;
    impl_->world.get<NetRelevancy>(impl_->singleton)->mode = mode;
}
NetRelevancyMode ServerReplication::relevancy_mode() const noexcept { return impl_->relevancy; }
std::unordered_set<std::uint64_t>& ServerReplication::relevancy_set() noexcept JAGE_LIFETIMEBOUND { return impl_->relevancy_pairs; }

InputHistory* ServerReplication::input_history(ecs::Entity e, std::uint64_t type, bool create) JAGE_LIFETIMEBOUND {
    const auto it = impl_->inputs.find(e.id() ^ type);
    if (it != impl_->inputs.end() && it->second.entity.id() == e.id()) return &it->second.history;
    if (!create) return nullptr;
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) return nullptr;
    InputSlot& s = impl_->inputs[e.id() ^ type];
    s = InputSlot{e, InputHistory(type, 128), std::vector<std::uint8_t>(t->size, 0), 0};
    return &s.history;
}

void ServerReplication::input_value(std::uint64_t type, std::span<const std::uint8_t> image, void* out) const {
    const Program* p = full_program(type);
    const schema::Type* t = schema::find_type(type);
    if (p == nullptr || t == nullptr || out == nullptr || image.size() < t->size || !defaults_copy_as_bytes(type)) return;
    std::memcpy(out, t->defaults, t->size);
    restore(*p, image.data(), out, impl_.get());
}

void ServerReplication::input_image(std::uint64_t type, const void* value, std::vector<std::uint8_t>& out) const {
    out.clear();
    if (const Program* p = full_program(type); p != nullptr && value != nullptr) {
        std::vector<NonFiniteLane> found;
        capture(*p, value, out, impl_.get(), &found);
        if (!found.empty()) impl_->non_finite.tell(ecs::Entity{}, "server", impl_->stats.non_finite_sent, found);
    }
}

LagCompensation& ServerReplication::lag() noexcept JAGE_LIFETIMEBOUND { return impl_->lag; }
const ServerStats& ServerReplication::stats() const noexcept JAGE_LIFETIMEBOUND { return impl_->stats; }
std::span<const std::uint8_t> ServerReplication::last_snapshot() const noexcept JAGE_LIFETIMEBOUND { return impl_->last_snapshot; }
void ServerReplication::record_wire_digest(bool on) {
    impl_->digest_on = on;
    impl_->digest = core::Sha256Stream{};
}
std::string ServerReplication::wire_digest() const {
    core::Sha256Stream copy = impl_->digest;
    return copy.finish().hex();
}

void ServerReplication::hold(ecs::Entity e, bool held, bool runs_on) {
    if (held) impl_->held.insert_or_assign(e.id(), runs_on ? impl_->tick : NetTick{});
    else impl_->held.erase(e.id());
}

void ServerReplication::hand_on(ecs::Entity e) {
    if (const auto at = impl_->slot_of_entity.find(e.id()); at != impl_->slot_of_entity.end()) impl_->ghosts[at->second].travels = true;
}

GhostInfo ServerReplication::ghost_info(ecs::Entity e) const {
    GhostInfo info;
    const auto it = impl_->slot_of_entity.find(e.id());
    if (it == impl_->slot_of_entity.end()) return info;
    const Ghost& g = impl_->ghosts[it->second];
    info.ghost = true;
    info.id = g.id;
    info.type = g.type != nullptr ? g.type->name : std::string();
    info.mode = g.mode;
    info.owner = g.owner;
    info.version = g.version;
    info.enabled = g.enabled;
    info.spawn_tick = g.spawn_tick;
    info.held = g.count;
    if (g.count != 0) {
        info.newest_tick = g.latest().tick;
        info.image_bytes = g.latest().owner_offset != 0 ? g.latest().owner_offset : g.latest().image.size();
    }
    static constexpr const char* kStates[] = {"none", "spawning", "live", "despawning"};
    for (const Connection& c : impl_->connections) {
        if (!c.used || it->second >= c.ghosts.size()) continue;
        const ClientGhost& cg = c.ghosts[it->second];
        const bool same = cg.id == g.id;
        info.connections.push_back(GhostConnectionInfo{c.id, same ? kStates[cg.state & 3u] : "none", same && cg.interest, same ? cg.acked_version : 0,
                                                       same ? cg.acked_tick : NetTick{}, same ? cg.priority : 0});
    }
    return info;
}

std::vector<GhostTypeStats> ServerReplication::type_stats() const {
    std::vector<GhostTypeStats> out;
    for (const auto& t : impl_->types.all()) out.push_back(detail::type_stats_of(*t));
    return out;
}

std::vector<std::int32_t> ServerReplication::interest(ecs::Entity connection) const {
    std::vector<std::int32_t> out;
    if (const Connection* c = impl_->connection_by_entity(connection))
        for (const std::uint32_t slot : c->interest) out.push_back(impl_->ghosts[slot].id);
    return out;
}

void ServerReplication::set_layer_states(std::span<const std::uint8_t> states) {
    impl_->layer_states.assign(states.begin(), states.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(states.size(), kMaxSnapshotLayers)));
    for (std::uint8_t& l : impl_->layer_states) l = std::min<std::uint8_t>(l, 2);
}

std::span<const std::uint8_t> ServerReplication::layer_states() const noexcept JAGE_LIFETIMEBOUND { return impl_->layer_states; }

void ServerReplication::stream_interest(const streaming::WorldIndex* index) {
    impl_->lag.use_index(nullptr, NetTick{});
    if (index != nullptr) impl_->interest.use_world(*index, impl_->config.interest_hops);
    else impl_->interest.use_grid(impl_->config.cell_size);
}

Interest::Kind ServerReplication::interest_kind() const noexcept { return impl_->interest.kind(); }

void ServerReplication::set_world_space(scene::WorldSpace space) noexcept {
    impl_->world_space = space;
    impl_->config.world_space = space;
    scene::set_world_space(impl_->world, space);
    impl_->interest.use_geodetic(space == scene::WorldSpace::Geodetic);
    impl_->lag.set_world_space(space);
}

scene::WorldSpace ServerReplication::world_space() const noexcept { return impl_->active_world_space(); }

}  // namespace jage::replication

JAGE_SYSTEM("net.server.receive", "net") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN).doc("the server's first system of a tick: connections, commands into the input histories, events, this tick's inputs into their components");
}
JAGE_SYSTEM("net.authority.track", "net") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(INT_MAX - 4).doc("check the movement of commanded bodies before persistence and snapshots");
}
JAGE_SYSTEM("net.server.send", "net") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(INT_MAX).doc("the server's last system of a tick: events out, ghost capture on change versions, interest, snapshots, the lag compensation record");
}
