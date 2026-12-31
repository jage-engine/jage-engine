#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <array>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/net/transport.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/components.hpp"
#include "jage/replication/interest.hpp"
#include "jage/replication/lag.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Replication over the transport (manual 27): ghosts, snapshots against acknowledged baselines, interest,
// input commands, prediction with rollback, interpolation, typed events and RPCs, lag compensation.
namespace jage::replication {

// The steps a server or an unsynchronised client owes: step m, floor(m 10^9 / hz) after the first update's scaled time, is due by an
// update whose `reach_ns` (the scaled time one real nanosecond after its frame's end) it does not pass.
struct StepCount {
    std::int64_t start = -1;  // the first update's scaled time, -1 before it
    std::uint64_t taken = 0;
    std::int64_t last = -1;  // the update before's scaled time
    // The steps to run now, at most `cap`: a longer stall is dropped, not caught up in a burst. A clock that went back starts over.
    [[nodiscard]] std::uint64_t due(std::int64_t now_ns, std::int64_t reach_ns, std::uint64_t hz, std::uint64_t cap) noexcept {
        if (start < 0 || now_ns < start) {
            *this = StepCount{};
            start = now_ns;
        }
        const std::uint64_t total = sim::steps_within(reach_ns - start, hz);
        const std::uint64_t owed = total > taken ? total - taken : 0;
        const auto half = static_cast<std::int64_t>(500'000'000u / std::max<std::uint64_t>(1, hz));
        const bool brief = last >= 0 && now_ns - last < 3 * half;
        last = now_ns;
        // a frame under a tick and a half leaves a second step that came due in the half tick before its end for the next frame
        const bool leaves = brief && owed >= 2 && owed <= cap && sim::steps_within(reach_ns - start - half, hz) < total;
        const std::uint64_t run = leaves ? owed - 1 : owed;
        taken = owed > cap ? total : taken + run;
        return std::min(run, cap);
    }
};
// A synchronised client's tick at a scaled time: its offset, the ticks at the clock reading `base_ns`, plus the ticks since. Counted
// from a recent base, the doubles hold the time since it, not the clock's whole value (a machine's uptime).
[[nodiscard]] constexpr double ticks_at(double offset, std::int64_t base_ns, std::int64_t ns, double hz) noexcept {
    return offset + static_cast<double>(ns - base_ns) * hz / 1e9;
}
// The ticks a synchronised client's target has passed at an update's reach: those before reach + 1 ns, as StepCount counts them.
[[nodiscard]] inline double ticks_reached(double offset, std::int64_t base_ns, std::int64_t reach_ns, double hz) noexcept {
    return std::ceil(offset + (static_cast<double>(reach_ns - base_ns) + 1.0) * hz / 1e9) - 1.0;
}

// The channels replication runs on; both ends use transport_config so the protocol id covers them.
constexpr std::uint8_t kChannelReliable = 0;    // events and RPCs, control
constexpr std::uint8_t kChannelSnapshot = 1;    // snapshots down, commands up
constexpr std::uint8_t kChannelBulk = 2;
constexpr std::uint8_t kChannelUnreliable = 3;  // unreliable events
constexpr std::uint8_t kChannelVoice = 4;
constexpr std::size_t kVoiceBytes = 200;
struct VoicePacket {
    std::int32_t speaker = 0;
    std::uint32_t sequence = 0;
    std::array<std::uint8_t, kVoiceBytes> opus{};
    std::size_t size = 0;
};
constexpr std::size_t kMaxCommandEntries = 16;  // input ticks one command packet carries per target at most
constexpr std::size_t kMaxCommandGroups = 16;   // targets one command packet carries at most, the server reads no more
constexpr std::size_t kMaxCommandBytes = 8 * 1024;  // a command packet at most: the server takes no larger message from a client
constexpr std::size_t kMaxSnapshotLayers = 32;   // runtime layer states a snapshot carries, two bits each
struct ReceiveRates {
    std::uint32_t command_rate = 480, unreliable_rate = 480, reliable_rate = 2048, reliable_burst = 8192;
};
// The receiving side's rate limits differ: a server bounds what each client may send it.
[[nodiscard]] net::Config transport_config(std::uint64_t protocol_id = net::kDefaultProtocolId, bool server = false, const ReceiveRates& rates = {});

// A ghost type: the same name on the server and every client, its prefab built the same way on both.
struct GhostConfig {
    std::string name;
    float importance = 1;
    NetGhostMode mode = NetGhostMode::Interpolated;
    std::uint8_t supported_modes = 7;  // a bit per NetGhostMode
    bool always_relevant = false;
    float enter_radius = 0;            // server: > 0 is this type's own relevance radius along the ground, 0 the general one
    float leave_radius = 0;            // server: where a known one leaves; at or below enter_radius a margin is added to that
    float height_limit = 0;            // server: with an enter_radius the most it may be above or below, 0 any height
};

// Event routes of an event component (an RPC carried by an entity): a bit per direction.
constexpr std::uint32_t kRouteToServer = 1, kRouteToClients = 2;
// A typed event (JAGE_EVENT) takes its route from the schema; an event component is registered with the routes it may travel.
// One of a module that may not travel is refused with an error, as an input is.
void register_event_component(std::uint64_t type, std::uint32_t routes);
[[nodiscard]] std::uint32_t event_component_routes(std::uint64_t type) noexcept;
[[nodiscard]] std::vector<std::uint64_t> event_component_types();
// A component that holds a connection's per-tick input (manual 27 "Input commands"); false, with an error, when its default value
// does not copy as bytes (defaults_copy_as_bytes) or its module may not put it on the wire.
[[nodiscard]] bool register_input(std::uint64_t type);
[[nodiscard]] bool is_input(std::uint64_t type) noexcept;

// One received typed event: who sent it (a connection entity) and its value in the event's layout.
struct ReceivedEvent {
    ecs::Entity connection{};
    std::uint64_t type = 0;
    std::vector<std::uint8_t> value;
    bool earlier_connection = false;  // a client's: a connect or switch came before the step that lists it, so the server before it sent it

    ReceivedEvent() = default;
    ReceivedEvent(ecs::Entity conn, std::uint64_t type_hash, std::vector<std::uint8_t> bytes, bool earlier = false) noexcept
        : connection(conn), type(type_hash), value(std::move(bytes)), earlier_connection(earlier) {}
    ReceivedEvent(const ReceivedEvent& other);
    ReceivedEvent& operator=(const ReceivedEvent& other);
    ReceivedEvent(ReceivedEvent&& other) noexcept;
    ReceivedEvent& operator=(ReceivedEvent&& other) noexcept;
    ~ReceivedEvent();
};

// The input history of one entity and input type: running press counts per tick, newest last.
struct InputEntry {
    NetTick tick{};
    std::vector<std::uint8_t> value;  // the input component, press counts as running totals
};
// A ring of `capacity` slots sorted by tick; a slot keeps its value's storage, so a full history adds without allocating.
class InputHistory {
public:
    explicit InputHistory(std::uint64_t type = 0, std::uint32_t capacity = 64) : type_(type), capacity_(capacity == 0 ? 1 : capacity) {}
    [[nodiscard]] std::uint64_t type() const noexcept { return type_; }
    // Stores the entry of `tick`, replacing one with the same tick; the oldest goes past the capacity.
    void add(NetTick tick, std::span<const std::uint8_t> value);
    // The newest entry at or before `tick`, null when none.
    [[nodiscard]] const InputEntry* at(NetTick tick) const noexcept JAGE_LIFETIMEBOUND;
    // The entries oldest first.
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] const InputEntry& operator[](std::size_t i) const noexcept JAGE_LIFETIMEBOUND { return slots_[slot(i)]; }
    [[nodiscard]] InputEntry& operator[](std::size_t i) noexcept JAGE_LIFETIMEBOUND { return slots_[slot(i)]; }
    [[nodiscard]] NetTick newest() const noexcept { return count_ == 0 ? NetTick{} : slots_[slot(count_ - 1)].tick; }
    // Drops the entries. The newest one's press counts stay what a sampled stream counts on from: the server has counted those presses.
    void clear() noexcept;
    // Drops the entries and the counts: a new stream from nothing.
    void restart() noexcept { count_ = 0; counted_.clear(); }
    // The image whose press counts stand before `tick`: the entry before it, else the newest one dropped by a clear or a full ring, null for none.
    [[nodiscard]] const std::uint8_t* counts_before(NetTick tick) const noexcept JAGE_LIFETIMEBOUND;
    // How often it was cleared.
    [[nodiscard]] std::uint32_t clears() const noexcept { return clears_; }
private:
    [[nodiscard]] std::size_t slot(std::size_t i) const noexcept { return (head_ + i) % capacity_; }
    std::uint64_t type_;
    std::uint32_t capacity_;
    std::vector<InputEntry> slots_;  // the ring, sized to the capacity on the first add
    std::uint32_t head_ = 0, count_ = 0;  // head_: the oldest entry's slot
    std::vector<std::uint8_t> counted_;  // the newest dropped image
    std::uint32_t clears_ = 0;
};

// A ring of the send settings: a ghost beyond `radius` from every focus goes at most every `interval` ticks (radius 0: no ring).
struct SendRing {
    float radius = 0;
    std::uint32_t interval = 1;
};

// The protocol version of this process for a game version (manual 27, "Protocol version"): the build's parts, the running game code and engine build.
[[nodiscard]] NetProtocolVersion protocol_version(std::uint32_t game);
// Why no session may open: a native networked type of a module that did not state NETWORK_TYPES or that one side alone holds (manual 27, "Protocol version"); empty: none.
[[nodiscard]] std::string unstated_network_type(std::span<const core::ModuleIdentity> modules);
[[nodiscard]] std::string unstated_network_type(const schema::Type& t, std::span<const core::ModuleIdentity> modules);  // of one type that travels

// The parts of a protocol version as bits: a refusal's mask, the key of its rate-limited line.
inline constexpr std::uint32_t kVersionEngine = 1, kVersionGame = 2, kVersionEvents = 4, kVersionComponents = 8, kVersionCode = 16, kVersionBuild = 32;
// A value of a part a server admits beside its own (jage serve --accept-code, --accept-build).
enum class VersionPart : std::uint8_t { Code = 0, Build = 1 };
struct AcceptedVersion {
    VersionPart part = VersionPart::Code;
    std::uint64_t value = 0;
};
// The parts for which a server refuses a client: code and build only when the server's own is known, an accepted value let through.
[[nodiscard]] std::uint32_t refused_parts(const NetProtocolVersion& client, const NetProtocolVersion& server, std::span<const AcceptedVersion> accept) noexcept;
enum class NetVersionStatus : std::uint32_t { None, UpdateRequired, ServerOutdated, Incompatible };
// The text a player sees for a version refusal: each part that differs with both values, the form without details when `server` is null.
[[nodiscard]] std::string version_refusal_text(const NetProtocolVersion& client, const NetProtocolVersion* server);
// The engine build part of this process: the first 12 hex digits of the engine commit, 0 when it is unknown.
[[nodiscard]] std::uint64_t build_part() noexcept;
// A code as 16 hex digits, a build as 12, as every line and text shows them.
[[nodiscard]] std::string code_text(std::uint64_t code);
[[nodiscard]] std::string build_text(std::uint64_t build);
// The accept list of jage serve: written once before the first world, on the main thread; net_world_create copies it into each server world.
void set_serve_accept(std::span<const AcceptedVersion> accept);
[[nodiscard]] std::vector<AcceptedVersion> serve_accept();

// One change of a connection's link state in the tick a receive saw it (manual 27, "Connection events").
struct NetConnectionEvent {
    ecs::Entity connection{};
    std::int32_t id = 0;              // its NetConnectionId; 0 on a client before the welcome
    NetLinkState state = NetLinkState::Connecting;
    NetDisconnectReason reason = NetDisconnectReason::None;  // Disconnected only
    std::uint16_t game_code = 0;                             // Disconnected only: the close's game-defined code
};

// A connection's numbers: the transport's and replication's own.
struct NetConnectionInfo {
    std::int32_t id = 0;
    NetTick newest_input{};           // server: the newest command tick it sent
    NetTick newest_snapshot{};        // server: the newest snapshot it acknowledged; client: the newest applied
    std::uint64_t snapshots = 0;      // sent to it (server) or received (client)
    net::ConnectionStats transport{};
};

// What a connection whose admission is open may send: unmarked events past the hold are dropped, marked ones past theirs close it.
struct HeldLimits {
    std::uint32_t events = 256;          // unmarked events held for the release; more are dropped and counted
    std::uint32_t bytes = 65536;         // the same bound in value bytes
    std::uint32_t admission_events = 64; // marked (admission) events read before the approval; more closes the connection
};

struct ServerConfig {
    std::uint32_t send_hz = 0;               // snapshots per second, a divisor of the base rate; 0: every tick
    std::uint32_t snapshot_bytes = 1150;     // per connection and snapshot, also bounded by the transport's send budget
    std::uint32_t history = 32;              // ghost versions kept as baselines
    std::uint32_t keyframe_ticks = 60;       // a baseline older than this is not used: the ghost goes whole (the 2 s loss floor at 30 Hz)
    std::uint32_t keyframe_after_unacked = 32;  // updates of a ghost without an acknowledgement before it goes whole
    float enter_radius = -1;                 // interest: below 0 everything (classroom, small rooms)
    float leave_radius = -1;                 // members stay until here (hysteresis); below the enter radius: the enter radius
    float cell_size = 64;
    float distance_priority = 0.02f;         // priority falls with distance to the focus by 1 / (1 + d * this)
    float owned_priority = 1.0f;             // multiplies the send priority of ghosts a connection owns
    bool require_approval = false;           // stream nothing to a connection before the game adds NetApproved
    bool auto_in_game = true;                // a client's request to go in game adds NetInGame; false: the game decides
    std::uint32_t neutral_after = 4;         // ticks without an input before a neutral one stands in
    std::uint32_t lag_ticks = 30;            // lag compensation history
    std::uint32_t max_events_per_tick = 256; // received from one connection per tick; more closes it
    HeldLimits held;                         // events of a connection whose admission is open (manual 27, "Events and RPCs")
    std::uint32_t command_burst = 64;        // command messages one connection may send at once; two a tick refill it, more are dropped
    std::uint32_t max_input_lead = 96;       // ticks ahead of the server an input may be for (at most 127); further ones are refused
    std::uint32_t max_invalid_per_second = 30;  // inputs and events outside their schema before the connection is closed
    const streaming::WorldIndex* world = nullptr;  // a streamed world: interest in buckets of its chunks; null: a grid of cell_size
    std::uint32_t interest_hops = 1;          // a streamed world: doors a query crosses into graph chunks (manual 27)
    std::array<SendRing, 3> rings{};          // further ghosts go less often; NetSendSettings carries them and the four above
    float carrier_radius = 100;               // a NetCarrier this near a focus, or under a character it sees, goes first
    std::uint32_t game_version = 0;           // NetProtocolVersion::game a client must match
    double version_seconds = 5;               // a connection that sent no matching protocol version by then is closed
    std::string server_name = "zone";
    std::vector<AcceptedVersion> accept;      // code and build values admitted beside the server's own (manual 27, "Protocol version")
    scene::WorldSpace world_space = scene::WorldSpace::Local;  // coordinate space of the server's world
};

struct ClientConfig {
    std::uint32_t input_redundancy = 4;      // ticks of input per command packet
    double correction_epsilon = 0.01;        // a predicted float further from the server's value is a correction
    float teleport_distance = 10;            // m past what a body's own pace covers: a longer way is a jump and snaps; 0: none does
    std::uint32_t min_interpolation_ticks = 2;
    std::uint32_t max_interpolation_ticks = 12;
    float target_command_slack = 2;          // ticks an input should arrive before the server needs it
    std::uint32_t prediction_history = 64;   // predicted ticks kept to compare with the server
    bool predict = true;                     // a thin client predicts nothing and runs no Predicted group again
    std::uint32_t max_resimulation = 64;     // ticks one correction may replay, at most 1024
    std::uint32_t predicted_spawn_ticks = 8; // a predicted spawn matches a server ghost spawned this close; unmatched, it goes this long after confirmation
    // a correction's jump of a predicted Transform is shown as an offset that fades (manual 27, "Correction smoothing")
    float correction_fade = 0.1f;            // seconds: the offset's time constant; 0 shows a correction at once
    float correction_speed = 3;              // m/s: the most the fading offset moves the presented position (5 cm a frame at 60 Hz)
    float correction_turn = 360;             // degrees/s: the same for the presented rotation
    float correction_snap = 2;               // m: an offset a correction would leave further than this (a teleport) is shown at once
    bool draw_between_steps = true;          // a frame draws the ghosts at its own time (manual 27, "Between two steps"); off: where the last step left them
    double stand_in_seconds = 120;           // how long a stand-in waits for the next server's body after a switch
    std::uint32_t max_held_bytes = 16u << 20;  // taken messages a step has not processed; the rest waits in the transport
    std::uint32_t game_version = 0;          // NetProtocolVersion::game this client says it speaks
    bool correction_log = false;             // an Info line per predicted ghost's correction (manual 27, "Correction attribution")
    std::uint32_t correction_log_per_second = 20;  // lines a second of predicted ticks at most; the rest are counted
};

struct GhostTypeStats {
    std::string name;
    std::uint64_t type = 0;
    std::uint64_t ghosts = 0;
    std::uint64_t bytes = 0;                 // sent (server) or received (client) since the start
    double kbps = 0;                         // over the last second, all connections together
    ecs::Entity prefab{};
    std::uint32_t image_bytes = 0;           // the fixed part of a ghost's image: its replicated components' bytes
    std::uint32_t buffers = 0;               // replicated buffer fields, each adding its elements to the image
};

// One ghost as the replication inspector shows it (manual 27 "Multiplayer play").
struct GhostConnectionInfo {
    std::int32_t connection = 0;
    const char* state = "none";              // none, spawning, live, despawning
    bool interest = false;
    std::uint32_t acked_version = 0;
    NetTick acked_tick{};
    float priority = 0;
};
struct GhostInfo {
    bool ghost = false;                      // false: the entity is no ghost of this world
    std::int32_t id = 0;
    std::string type;
    NetGhostMode mode = NetGhostMode::Interpolated;
    std::int32_t owner = 0;
    bool predicted = false;                  // a client predicts it
    bool enabled = true;                     // the ECS enable bit: the server's newest version, the state a client applied
    std::uint32_t version = 0;               // server: versions captured since the spawn
    NetTick spawn_tick{}, newest_tick{};     // newest: the server's newest version, a client's newest snapshot of it
    std::uint32_t held = 0;                  // versions (server) or snapshots (client) kept
    std::uint32_t capacity = 0;              // client: the most snapshots it keeps
    std::uint64_t image_bytes = 0;           // the newest image
    std::vector<GhostConnectionInfo> connections;  // server: each connection's view of it
};

struct ServerStats {
    std::uint64_t ticks = 0, snapshots = 0, snapshot_bytes = 0, spawns = 0, despawns = 0, updates = 0, keyframes = 0;
    std::uint64_t shared_bodies = 0, encoded_bodies = 0;  // bodies reused for another connection on the same baseline, bodies encoded
    std::uint64_t slot_visits = 0;  // ghost entries the snapshots' two passes over each connection's known ghosts walked
    std::uint64_t commands = 0, inputs_applied = 0, inputs_late = 0, inputs_missing = 0, inputs_refused = 0;
    std::uint64_t inputs_neutral = 0;        // of the missing ones: ticks a target took the neutral input, none within neutral_after
    std::uint64_t inputs_invalid = 0, commands_dropped = 0;  // inputs and events outside their schema; commands over the per-tick cap
    std::uint64_t events_sent = 0, events_received = 0, events_refused = 0;
    std::uint64_t events_overflow_closed = 0;  // connections closed for exceeding ServerConfig::max_events_per_tick
    // events of a connection whose admission is open: held, handed to the game after its approval, dropped with a refused or closed one
    std::uint64_t events_held = 0, events_released = 0, events_dropped = 0;
    std::uint64_t held_overflow_dropped = 0; // unmarked events dropped because their connection's hold was full
    std::uint64_t held_overflow_closed = 0;  // connections closed for sending more admission events than HeldLimits::admission_events
    std::uint64_t held_bytes_max = 0;        // the most value bytes one connection held
    std::uint64_t non_finite_sent = 0;       // NaN or infinite float lanes the world wrote, each sent as its default
    std::uint64_t versions_refused = 0, version_replies = 0;  // connections refused for their protocol version, and those sent the server's version
    std::uint64_t ghosts = 0, connections = 0, in_game = 0;
    std::uint64_t ghost_slots = 0;                    // the ghost table's size: the living ghosts and those a connection has not given up
    std::uint64_t out_of_sending = 0, taken_out = 0;  // connections that get no snapshot now for acknowledging none, and how often one was taken out
    double interest_mean = 0;                // ghosts per interest set over the last send
    double send_ns = 0, receive_ns = 0;      // of the last tick
    double capture_ns = 0, snapshot_ns = 0;  // of the last send: the ghost capture, the snapshots of every connection

    // of the last send, adding up to snapshot_ns: the interest index, the sets and snapshots, the transport's part in slot order
    double index_ns = 0, build_ns = 0, queue_ns = 0;
    double sets_ns = 0, encode_ns = 0;       // of the last send, summed over the connections whatever thread ran them
    double interest_ns = 0;                  // of the last send: index_ns plus sets_ns
    double parse_ns = 0;                     // of the last receive: the command messages read ahead, part of receive_ns
    std::uint32_t workers = 1;               // threads the last send's connections were spread over
    double lag_ns = 0;                       // of the last tick: the lag compensation's history write
    std::uint64_t rewinds = 0;
    std::uint64_t rest_repeats = 0;          // records of an unchanged final state sent to confirm a rest (NetExtrapolation)
    std::uint64_t timelines = 0;             // restores to an earlier step: each starts a snapshot timeline
    std::uint64_t commands_of_old_timeline = 0;  // command messages acknowledging a timeline before the current, dropped
    std::uint64_t commands_read_ahead = 0;   // command messages of accepted versions read before the receive applied them
};

struct ClientStats {
    std::uint64_t snapshots = 0, snapshot_bytes = 0, malformed = 0, stale = 0, spawns = 0, despawns = 0;
    std::uint64_t timelines = 0;                  // the server's restores to an earlier step this client followed
    std::uint64_t snapshots_of_old_timeline = 0;  // snapshots of a timeline before the current, dropped
    std::uint64_t corrections = 0, resimulated_ticks = 0, predictions_checked = 0;
    std::uint64_t commands = 0, events_sent = 0, events_received = 0;
    std::uint32_t command_groups = 0;   // input groups the last command packet carried: 0 until the client sends inputs
    std::uint64_t non_finite_sent = 0;  // NaN or infinite float lanes in inputs and events, each sent as its default
    std::uint64_t skipped_ticks = 0;       // owed ticks a frame beyond max_steps_per_frame skipped to run the newest up to the target
    std::uint64_t reconcile_skipped = 0;   // new server states of predicted ghosts left unchecked: the clock was not ahead of them
    std::uint64_t ticks_unsent = 0;        // ticks of a frame beyond the 16 its command packet carries, sent never
    double clock_error_ticks = 0;          // the clock's estimate of the server's tick against the newest snapshot's bound: above 0 ahead
    std::uint64_t clock_placements = 0;    // moves of the step count on its frame lattice: locks, gap changes and the slack's lattice steps
    std::uint64_t step_pairs = 0;          // frames that ran two steps or more after a frame that ran none
    double clock_margin_ticks = 0;         // the last frame's step count: its distance to the nearest tick boundary
    bool clock_locked = false;             // the last frame's count stood locked to the client's frame lattice
    std::uint64_t clock_unlocked_frames = 0;  // synchronised frames whose count was not locked
    double clock_placement_ticks = 0;      // the count's placement beside the held estimate, in ticks
    double rtt_ms = 0, interpolation_ticks = 0, interpolation_timeline = 0, command_slack = 0, lead_ticks = 0;
    double jitter_ticks = 0;  // the snapshot jitter the interpolation delay allows for, in ticks of the scaled clock
    std::uint64_t ghosts = 0;
    double correction_max = 0;          // m: the largest jump of a predicted position a correction made
    double presented_step_max = 0;      // m: the most a fading offset shrank in one frame, the correction's share of a drawn step
    std::uint64_t correction_snaps = 0; // a ghost's correction shown at once: beyond correction_snap, or without fading
    std::uint64_t fade_frames = 0, fade_ns = 0;  // frames that presented a fading offset, and the time applying took
    std::uint64_t draw_frames = 0, draw_ns = 0;  // presented frames, and the time drawing the ghosts and restoring them took
    std::uint64_t drawn_ghosts = 0;     // the last frame's ghosts drawn beside their simulated pose
    std::uint64_t switches = 0;         // server switches whose new body arrived
    double switch_ms = 0;               // of the last: from the switch to the next server's owned ghost spawned
    std::uint64_t held_bytes = 0, held_bytes_max = 0;  // message bytes taken and not yet processed: now, and the most since the start
    std::uint64_t extrapolated = 0;     // ghost steps drawn past the newest state (NetExtrapolation)
    double extrapolated_ticks_max = 0;  // the most ticks a ghost ran on
    double resync_max = 0;              // m: the largest difference a run-on ghost's newer state made, drawn by the correction fade
    std::uint64_t resync_snaps = 0;     // such a difference shown at once: beyond correction_snap, or without fading
    std::uint64_t corrected_ghosts = 0; // predicted ghosts a correction found apart, each counted once in the correction table
    std::uint64_t correction_lines = 0, correction_lines_dropped = 0;  // the correction log's lines, and those its rate left out
};

// One row of a client's correction table (manual 27, "Correction attribution"): the field that decided a predicted ghost's correction.
struct CorrectionField {
    std::string type;                   // the ghost type
    std::string component;              // empty for a cause of the whole ghost
    std::string field;                  // the path in the component, or the cause in parentheses
    std::uint64_t first = 0;            // corrections of a ghost this field was the first difference of
    std::uint64_t near_step = 0;        // of those, at most 1.5 steps apart with a value off the grid: a difference, not attributed
    double max_difference = 0;          // the largest lane distance seen, numbers only
    double step = 0;                    // the field's quantisation step, 0 when it has none
};
// The table as text: a header and a row each, most corrections first.
[[nodiscard]] std::string correction_table_text(std::span<const CorrectionField> rows);
// The process's correction log beside each client's ClientConfig::correction_log: jage play --net-correction-log.
void set_correction_log(bool on) noexcept;
[[nodiscard]] bool correction_log() noexcept;

class Authority;
class Protection;
class ServerReplication;
class ClientReplication;

// The server side of a world: its systems run in the simulation's steps (receive first in Input, send last in LateSimulation).
class ServerReplication {
public:
    // `transport` outlives this; the clock is monotonic nanoseconds (tests pass a virtual one).
    ServerReplication(ecs::World& world, sim::Simulation& simulation, net::Server& transport, ServerConfig config = {},
                      std::function<std::int64_t()> clock = {});
    ~ServerReplication();
    Protection& protection() noexcept;
    Authority& authority() noexcept;
    ServerReplication(const ServerReplication&) = delete;
    ServerReplication& operator=(const ServerReplication&) = delete;

    [[nodiscard]] ecs::World& world() noexcept;
    [[nodiscard]] sim::Simulation& simulation() noexcept;
    [[nodiscard]] net::Server& transport() noexcept;
    [[nodiscard]] const ServerConfig& config() const noexcept JAGE_LIFETIMEBOUND;
    void set_world_space(scene::WorldSpace space) noexcept;
    [[nodiscard]] scene::WorldSpace world_space() const noexcept;
    void set_require_approval(bool on) noexcept;  // a hosted server turns it on (manual 29)
    [[nodiscard]] NetTick tick() const noexcept;
    void set_session(std::uint64_t session) noexcept;

    // Ghost types. The prefab is disabled and kept as the template a spawn copies.
    bool register_prefab(ecs::Entity prefab, const GhostConfig& config);
    [[nodiscard]] ecs::Entity prefab(std::uint64_t type) const noexcept;
    // The registered name, empty for an unknown or ad hoc type.
    [[nodiscard]] std::string_view prefab_name(std::uint64_t type) const noexcept JAGE_LIFETIMEBOUND;
    // A ghost of a registered type: a copy of its prefab, enabled, owned by `owner` (0: the server).
    ecs::Entity spawn(std::uint64_t type, std::int32_t owner = 0);
    [[nodiscard]] ecs::Entity ghost_entity(std::int32_t ghost_id) const noexcept;
    [[nodiscard]] GhostInfo ghost_info(ecs::Entity e) const;
    // Whether a ghost with a relevance radius of its own is known to a client at a place in the world's coordinates: its leave radius and
    // `margin` along the ground, its height limit likewise. False for one that follows the general radius.
    [[nodiscard]] bool in_own_radius(ecs::Entity ghost, const schema::Vec3d& place, double margin = 0) const noexcept;

    // Connections: the entity of a NetConnectionId, null when none.
    [[nodiscard]] ecs::Entity connection(std::int32_t id) const noexcept;
    void set_voice_relay(bool enabled) noexcept;
    [[nodiscard]] bool set_voice_route(std::int32_t speaker, std::int32_t listener, bool enabled);
    [[nodiscard]] std::vector<ecs::Entity> connections() const;
    // A connection whose protocol version matched: before it, no admission, command, event or snapshot.
    [[nodiscard]] bool version_matched(ecs::Entity connection) const noexcept;
    // The admitter refused the connection: what it held goes, and what it sends until it closes is dropped.
    void drop_held(ecs::Entity connection) noexcept;
    [[nodiscard]] bool configure_before_listen(net::ServerConfig config, std::uint32_t max_events_per_tick);
    // The bounds of HeldLimits from now on; a hold already fuller than a smaller bound keeps what it has.
    void set_held_limits(const HeldLimits& limits) noexcept;
    // The link state changes the last receive saw, valid until the next receive.
    [[nodiscard]] std::span<const NetConnectionEvent> connection_events() const noexcept JAGE_LIFETIMEBOUND;
    // False when the entity is no live connection of this server.
    [[nodiscard]] bool connection_info(ecs::Entity connection, NetConnectionInfo& out) const;
    // the machine a connection comes from, a web player's too (Link::remote)
    [[nodiscard]] net::Address remote_address(ecs::Entity connection) const;
    // the same of the connection in a transport slot (NetConnection::slot)
    [[nodiscard]] net::Address slot_address(std::uint32_t slot) const;

    // Typed events: `connection` null sends to every connection in game. False when the route forbids it or the type is unknown.
    bool send_event(std::uint64_t type, const void* value, ecs::Entity connection = {}, bool reliable = true);
    template <typename T> bool send(const T& value, ecs::Entity connection = {}, bool reliable = true) {
        return send_event(schema::type_hash_of<T>(), &value, connection, reliable);
    }
    // What arrived this tick, valid until the next receive.
    [[nodiscard]] std::span<const ReceivedEvent> received() const noexcept JAGE_LIFETIMEBOUND;

    // Relevancy overrides: pairs of a connection id and a ghost id, read by the next send.
    void set_relevancy_mode(NetRelevancyMode mode) noexcept;
    [[nodiscard]] NetRelevancyMode relevancy_mode() const noexcept;
    [[nodiscard]] std::unordered_set<std::uint64_t>& relevancy_set() noexcept JAGE_LIFETIMEBOUND;  // key: connection id << 32 | ghost id

    [[nodiscard]] InputHistory* input_history(ecs::Entity e, std::uint64_t type, bool create = false) JAGE_LIFETIMEBOUND;
    // An input value from a history entry (wire entity ids become this world's) and an entry from a value.
    void input_value(std::uint64_t type, std::span<const std::uint8_t> image, void* out) const;
    void input_image(std::uint64_t type, const void* value, std::vector<std::uint8_t>& out) const;
    [[nodiscard]] LagCompensation& lag() noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const ServerStats& stats() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::vector<GhostTypeStats> type_stats() const;
    // The bytes of the last snapshot sent: the check that the protocol id follows the wire format hashes them.
    [[nodiscard]] std::span<const std::uint8_t> last_snapshot() const noexcept JAGE_LIFETIMEBOUND;
    // SHA-256 over every message handed to the transport since it was switched on (client slot, channel, size, bytes), in hex.
    void record_wire_digest(bool on);
    [[nodiscard]] std::string wire_digest() const;
    // A body the game disabled while it waits out of play (a zone handover): clients keep drawing it enabled, as it stood. With `runs_on`
    // its owner is sent no state after this tick's and predicts on: the body is on its way to the server the owner switches to.
    void hold(ecs::Entity e, bool held, bool runs_on = false);
    // A body another server took over: what the game writes to its NetOwner until its despawn reaches no client, so the player it
    // belongs to still knows it as its own when it switches.
    void hand_on(ecs::Entity e);
    // Peer snapshots carry only a non-owner's fields and never import a foreign entity id.
    [[nodiscard]] std::vector<std::uint8_t> peer_snapshot(ecs::Entity e) const;
    [[nodiscard]] ecs::Entity peer_mirror(ecs::Entity previous, std::span<const std::uint8_t> bytes);
    // A connection's interest set (ghost ids), as the last send built it.
    [[nodiscard]] std::vector<std::int32_t> interest(ecs::Entity connection) const;
    // The runtime layer states of the streamed world (streaming::LayerState values, at most kMaxSnapshotLayers), in every snapshot from
    // the next send: a client holds the newest snapshot's (manual 27, "Runtime layers").
    void set_layer_states(std::span<const std::uint8_t> states);
    [[nodiscard]] std::span<const std::uint8_t> layer_states() const noexcept JAGE_LIFETIMEBOUND;
    // Interest over a streamed world's chunks from the next send; null goes back to the grid of cell_size. The index need not outlive it.
    void stream_interest(const streaming::WorldIndex* index);
    [[nodiscard]] Interest::Kind interest_kind() const noexcept;

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

// The client side: it sends inputs and acknowledgements, applies snapshots, predicts owned ghosts and interpolates the rest.
class ClientReplication {
public:
    ClientReplication(ecs::World& world, sim::Simulation& simulation, net::Client& transport, ClientConfig config = {},
                      std::function<std::int64_t()> clock = {});
    ~ClientReplication();
    Protection& protection() noexcept;
    ClientReplication(const ClientReplication&) = delete;
    ClientReplication& operator=(const ClientReplication&) = delete;

    [[nodiscard]] ecs::World& world() noexcept;
    [[nodiscard]] sim::Simulation& simulation() noexcept;
    [[nodiscard]] net::Client& transport() noexcept;
    [[nodiscard]] const ClientConfig& config() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] scene::WorldSpace world_space() const noexcept;
    void set_session(std::uint64_t session) noexcept;

    bool register_prefab(ecs::Entity prefab, const GhostConfig& config);
    // A ghost this client predicts into being (a projectile it fires): the server's spawn of the type takes it over, a rollback or a
    // confirmation without one removes it.
    ecs::Entity spawn_predicted(std::uint64_t type);
    [[nodiscard]] ecs::Entity ghost_entity(std::int32_t ghost_id) const noexcept;
    [[nodiscard]] GhostInfo ghost_info(ecs::Entity e) const;
    [[nodiscard]] ecs::Entity connection() const noexcept;
    // The bytes of the last command message sent: the check that the protocol id follows the wire format hashes them.
    [[nodiscard]] std::span<const std::uint8_t> last_commands() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool send_voice(std::uint32_t sequence, std::span<const std::uint8_t> opus);
    [[nodiscard]] std::vector<VoicePacket> take_voice();
    [[nodiscard]] std::int32_t connection_id() const noexcept;
    // The link state changes the last receive listed; a connect's or switch's own wait for the next receive.
    [[nodiscard]] std::span<const NetConnectionEvent> connection_events() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] NetConnectionInfo connection_info() const;
    // Closes the connection; the server learns the reason (manual 27, "Connection events").
    void close(NetDisconnectReason reason = NetDisconnectReason::Requested);
    // Feedback for the latest join or switch, including a refused ticket before the transport starts.
    [[nodiscard]] NetVersionStatus version_status() const noexcept;
    void clear_version_refusal();
    [[nodiscard]] const std::string& version_refusal_text() const noexcept JAGE_LIFETIMEBOUND;
    // While on, predicted ghosts show the newest server state in every step and are not Simulated; inputs, snapshots and the clock go on.
    // Off: the next step predicts again from that state (manual 27, "Prediction without ground").
    void hold_prediction(bool on);
    // Session::switch_server's reset: every ghost goes but the own ones, which stay as NetStandIn until the next server's (manual 27). With
    // the tick of the old server the travelling body is of they are predicted on, and their commands after it go to the next server.
    void begin_switch(NetTick from = {});
    // Session::connect's reset after a read loss: every ghost, stand-in, input and baseline of the old server goes, and the connection's id until the next welcome.
    void begin_rejoin();

    bool send_event(std::uint64_t type, const void* value, bool reliable = true);
    template <typename T> bool send(const T& value, bool reliable = true) { return send_event(schema::type_hash_of<T>(), &value, reliable); }
    [[nodiscard]] std::span<const ReceivedEvent> received() const noexcept JAGE_LIFETIMEBOUND;

    // The predicted tick the next step simulates and the steps due at an update of scaled time `now_ns` whose frame reaches `reach_ns`
    // (one real nanosecond after its end, Session::update): the session driver runs them.
    [[nodiscard]] NetTick predicted_tick() const noexcept;
    [[nodiscard]] std::uint32_t steps_due(std::int64_t now_ns, std::int64_t reach_ns) noexcept;
    // Takes what the transport received and notes the time it arrived, for the next step: the session calls it on a frame without one.
    void take_arrivals();
    // Updates the transport alone (Session::update_transport, a paused game's receive group); the call that completes the connection sends the version.
    void update_transport(std::int64_t now_ns);
    // Forgets what take_arrivals kept: a new connection must not process the old one's messages
    void discard_arrivals();
    // Reads what arrived up to a close no receive read yet (Session::connect); its events wait for the next receive, as a call's own do.
    void read_close();
    // The clock the transport runs on (heartbeats, timeouts) when the replication's own clock is scaled (Time.timeScale); unset: the same.
    void set_transport_clock(std::function<std::int64_t()> clock);
    [[nodiscard]] bool synchronised() const noexcept;
    [[nodiscard]] InputHistory* input_history(ecs::Entity e, std::uint64_t type, bool create = false) JAGE_LIFETIMEBOUND;
    void input_value(std::uint64_t type, std::span<const std::uint8_t> image, void* out) const;
    void input_image(std::uint64_t type, const void* value, std::vector<std::uint8_t>& out) const;
    [[nodiscard]] const ClientStats& stats() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::vector<GhostTypeStats> type_stats() const;
    // The correction table, most corrections first, and its reset; the log of each correction on or off.
    [[nodiscard]] std::vector<CorrectionField> correction_fields() const;
    void reset_correction_fields() noexcept;
    void set_correction_log(bool on) noexcept;
    void set_draw_between_steps(bool on) noexcept;  // ClientConfig::draw_between_steps from the next frame on
    // The runtime layer states the newest applied snapshot carried, and its tick (invalid before the first).
    [[nodiscard]] std::span<const std::uint8_t> layer_states() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] NetTick layer_tick() const noexcept;
    // Before the Presentation group (Session::update): every ghost and DrawnBetweenSteps entity where the frame draws it, a fading correction
    // on top, in Transform and the subtree's LocalToWorld; both and NetTime's views stay until present_end puts the step's back before the next one.
    void present_begin(double frame_seconds);
    void present_end();
    // How far the frame draws predicted ghosts from the tick before the newest (0) to it (1); -1 where the step left them.
    [[nodiscard]] double drawn_part() const noexcept;
    // The offset a predicted ghost is presented with (false: none).
    [[nodiscard]] bool correction_offset(ecs::Entity e, schema::Vec3& position, schema::Quat& rotation) const;
    // The simulated pose of a ghost or a DrawnBetweenSteps entity drawn elsewhere until the next step (false: its Transform is the simulated one).
    [[nodiscard]] bool simulated_pose(ecs::Entity e, scene::Transform& out) const;
    // The newest server state held of a ghost's component, as an image (codec.hpp); null without one.
    [[nodiscard]] const std::uint8_t* received_image(std::int32_t ghost, std::uint64_t component) const JAGE_LIFETIMEBOUND;

    struct Impl;
private:
    friend class Session;
    [[nodiscard]] std::span<const std::uint8_t> prepare_version();
    void hold_version() noexcept;
    [[nodiscard]] bool version_sent() const noexcept;
    void defer_event_expiry(bool defer);
    [[nodiscard]] bool check_protocol(std::uint64_t local, std::uint64_t target);
    std::unique_ptr<Impl> impl_;
};

// The replication state of a world, when a server or a client replicates it.
[[nodiscard]] ServerReplication* server_of(const ecs::World& w) noexcept;
[[nodiscard]] ClientReplication* client_of(const ecs::World& w) noexcept;
[[nodiscard]] NetRole role_of(const ecs::World& w) noexcept;

}  // namespace jage::replication

JAGE_FP_STRICT_END
