#pragma once
#include <cstdint>

#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The components replication keeps in a networked world (manual 27): connections, ghosts, ownership, time, events and inputs.
namespace jage::replication {

// A server tick: 0 is invalid, ticks compare by their wrapping distance.
struct NetTick {
    std::uint32_t value = 0;
    [[nodiscard]] bool valid() const noexcept { return value != 0; }
    [[nodiscard]] std::int32_t since(NetTick older) const noexcept { return static_cast<std::int32_t>(value - older.value); }
    [[nodiscard]] bool newer_than(NetTick o) const noexcept { return since(o) > 0; }
    friend bool operator==(NetTick a, NetTick b) noexcept { return a.value == b.value; }
};
[[nodiscard]] constexpr NetTick tick_at(std::uint32_t v) noexcept { return NetTick{v == 0 ? 1u : v}; }

// A button press inside an input component: the presses of this tick. The client sends running totals, so no press is lost.
struct InputPress {
    std::uint32_t count = 0;
};
// The presses one tick applies at most, whatever a running total jumps by (a press a frame at 240 frames and 30 Hz is 8).
inline constexpr std::uint32_t kMaxPressesPerTick = 16;

enum class NetRole : std::uint8_t { None = 0, Server = 1, Client = 2, ThinClient = 3 };
// Standing and Resumed: a client's connection events alone, NetConnection::state stays Connected (NetServerStanding; a server reads NetClientStanding).
enum class NetLinkState : std::uint8_t { Connecting = 0, Connected = 1, Disconnected = 2, Standing = 3, Resumed = 4 };
enum class NetGhostMode : std::uint8_t { Interpolated = 0, Predicted = 1, OwnerPredicted = 2 };
enum class NetRelevancyMode : std::uint8_t { Disabled = 0, SetIsRelevant = 1, SetIsIrrelevant = 2 };
// Why a connection closed: the transport's reasons (net::DisconnectReason, the same values) and ClosedByPeer for a plain close of the other end.
enum class NetDisconnectReason : std::uint8_t {
    None = 0, Requested = 1, Timeout = 2, Denied = 3, TokenExpired = 4, ConnectFailed = 5, ProtocolError = 6, ServerShutdown = 7,
    VersionMismatch = 8, NotApproved = 9, AuthenticationFailed = 10, ClosedByPeer = 11
};

// A connection entity: one per client on the server, one on a client. `session` names the world's session for the C# surface.
struct NetConnection {
    std::uint32_t slot = 0;          // the transport's client index (server), 0 on a client
    NetLinkState state = NetLinkState::Connecting;
    std::uint16_t game_code = 0;     // the game-defined disconnect code, 0 when unspecified and on every close replication makes itself; kept like reason
    NetDisconnectReason reason = NetDisconnectReason::None;  // why it closed, once Disconnected; a client keeps it until the next welcome
    std::uint64_t client_id = 0;     // from the connect token
    std::uint64_t session = 0;
};
struct NetConnectionId {
    std::int32_t value = 0;          // 1 and up, assigned by the server
};
struct NetServerStanding {           // client, on its connection: the server's process lives and takes no step (a player who hosts loads a level)
    float seconds = 0;               // so far
};
struct NetClientStanding {           // server, on a connection: its client's process lives and plays nothing (a standing main thread, an app in the background)
    float seconds = 0;               // so far
};
struct NetInGame {};                 // snapshots flow to (server) or are applied by (client) a connection in game
struct NetApproved {};               // a server that asks for approval streams nothing before the game adds this
struct NetDisconnectRequest {
    std::uint16_t game_code = 0;     // the game-defined disconnect code, 0 when unspecified
    NetDisconnectReason reason = NetDisconnectReason::None;  // closed at the next receive; the peer learns it (None: Requested)
};
struct NetCommandTarget {
    schema::EntityRef target{};      // the entity the connection's inputs drive
};
struct NetFocus {
    schema::Vec3d position{};        // the connection's interest focus in world coordinates, else the position of its command target
};
struct NetSeesAll {};                // server, on a connection: every placed ghost is in its interest, at the full rate and without the distance falloff
struct NetPriorityEntry {
    std::int32_t ghost = 0;          // NetGhost::id
    float weight = 1;                // multiplied into the ghost's send priority for this connection (finite, 0 to 1e6)
};
struct NetConnectionPriority {       // server, on a connection: per-ghost priority multipliers for this connection
    schema::Buffer<NetPriorityEntry> entries{};
};

struct NetGhost {
    std::int32_t id = 0;             // stable for the ghost's life, never reused
    std::uint64_t type = 0;          // the prefab's name hash
    NetTick spawn_tick{};
    NetGhostMode mode = NetGhostMode::Interpolated;
};
struct NetGhostPrefab {
    std::uint64_t type = 0;
};
struct NetOwner {
    std::int32_t connection = 0;     // the owner's NetConnectionId, 0 for the server
};
struct NetOwnedLocally {};           // client: this ghost belongs to this client
struct NetStandIn {};                // client: an owned body kept from the server before a switch until the new server's is spawned
// Server: an arrived body its owner has kept commands for. It is not simulated before the first of them, at most for `ticks`.
struct NetAwaitsCommand {
    std::uint32_t ticks = 30;
};
enum class NetSwitchPhase : std::uint8_t { Waiting = 0, Arrived = 1, Failed = 2, TimedOut = 3 };
// Client, on the connection entity: its newest switch in place, and the seconds since it began (at its end: how long it took).
struct NetSwitch {
    NetSwitchPhase phase = NetSwitchPhase::Waiting;
    float seconds = 0;
};
struct NetPredicted {};              // client: this ghost is predicted, not interpolated
struct NetPredictedSpawn {            // client: spawned by prediction, waiting for the server's ghost of its type
    NetTick tick{};
};
struct Simulated {};                 // simulated in this tick: every ghost on the server, the predicted ghosts on a client
struct NetAutoCommandTarget {
    bool enabled = true;             // the owner's inputs reach this ghost without a NetCommandTarget
};
struct NetInterpolationDelay {
    std::uint32_t ticks = 0;         // server: how far the owner's view lagged its inputs, for lag compensation
};
struct NetImportance {
    float value = 1;                 // scales the ghost's send priority
};
struct NetAlwaysRelevant {};         // in every interest set
// Server: how far around a focus this ghost is relevant, in place of its type's or the zone's radius (manual 27, "Interest").
struct NetRelevanceRadius {
    float enter_radius = 0;          // metres along the ground, 0: its type's or the zone's
    float leave_radius = 0;          // where a client that knows it loses it; at or below enter_radius a margin is added to that
    float height_limit = 0;          // the most it may be above or below the focus, 0: any height
};
struct NetCarrier {};                // others stand on it and are carried: a predicting client puts it on its predicted timeline
// On a ghost: a client lets it run on past its newest state, and the server confirms its rest (manual 27, "Extrapolation").
struct NetExtrapolation {
    std::uint32_t max_ticks = 20;    // simulation ticks past the newest state; 0 holds, as a ghost without the component
};
// On a root entity of a client world that a step places beside a ghost: the frame draws it with the ghosts (manual 27, "Between two steps").
struct DrawnBetweenSteps {
    schema::EntityRef ghost{};       // the ghost whose drawn offset moves it; null: drawn between its own last two steps
};

struct NetEventSource {
    schema::EntityRef connection{};  // the connection an event entity arrived from
};
struct NetEventTarget {
    schema::EntityRef connection{};  // the connection to send to; null broadcasts to every connection in game
};

struct NetTime {
    NetTick server_tick{};           // the tick being simulated; on a client the predicted tick
    float server_tick_fraction = 1;
    NetTick interpolation_tick{};    // client: the tick the client drew for remote ghosts, never past the newest snapshot
    float interpolation_fraction = 0;  // from the tick before it (0) to it (1), the view lag compensation takes
    NetTick confirmed_tick{};        // client: the newest snapshot applied
    std::uint8_t resimulating = 0;   // 1 while a client replays ticks after a correction
    float rtt_ms = 0;
};
struct NetTickRate {
    std::uint32_t simulation_hz = 30;
    std::uint32_t send_hz = 30;
    std::uint32_t max_steps_per_frame = 4;
    std::uint32_t interpolation_ticks = 2;
};
struct NetWorldInfo {
    NetRole role = NetRole::None;
    std::uint64_t session = 0;
};
struct NetDriver {
    std::uint64_t session = 0;       // the transport of the world's session
};
struct NetRelevancy {
    NetRelevancyMode mode = NetRelevancyMode::Disabled;
    std::uint64_t session = 0;
};
// The replication protocol of a world, compared part by part when a client connects (manual 27, "Protocol version").
struct NetProtocolVersion {
    std::uint32_t engine = 0;        // the wire format of this engine build
    std::uint32_t game = 0;          // the game's own version, raised when its wire keeps its shape and changes its meaning
    std::uint64_t events = 0;        // the network events, event components and inputs, with their routes and fields
    std::uint64_t components = 0;    // the replicated components and their fields
    std::uint64_t code = 0;          // the game's sources: a sources hash's first 16 hex digits, 0 when none is known
    std::uint64_t build = 0;         // the engine build: its commit's first 12 hex digits, 0 when unknown
};
// Server: what each snapshot may carry and how often a far ghost goes (manual 27, "Send settings"), read at every send.
struct NetSendSettings {
    std::uint32_t snapshot_bytes = 1150;  // per connection and snapshot, also bounded by the transport's send budget
    float enter_radius = -1;         // interest: below 0 everything
    float leave_radius = -1;
    float distance_priority = 0.02f;
    float ring1_radius = 0;          // beyond it from every focus a ghost goes at most every ring1_interval ticks; 0: no ring
    std::uint32_t ring1_interval = 1;
    float ring2_radius = 0;
    std::uint32_t ring2_interval = 1;
    float ring3_radius = 0;
    std::uint32_t ring3_interval = 1;
    std::uint32_t send_hz = 0;       // snapshots per second and connection, a divisor of the simulation rate; 0: the server's own rate
    float carrier_radius = 100;      // a NetCarrier this near a focus, or under a character the connection sees, goes first into a snapshot
    float owned_priority = 1;        // multiplies the send priority of ghosts this connection owns, up to 1e6; 0 counts as 1
};

}  // namespace jage::replication

JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetTick, "NetTick");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::InputPress, "InputPress");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetConnection, "NetConnection");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetConnectionId, "NetConnectionId");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetInGame, "NetInGame");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetServerStanding, "NetServerStanding");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetClientStanding, "NetClientStanding");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetApproved, "NetApproved");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetDisconnectRequest, "NetDisconnectRequest");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetCommandTarget, "NetCommandTarget");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetFocus, "NetFocus");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetGhost, "NetGhost");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetGhostPrefab, "NetGhostPrefab");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetOwner, "NetOwner");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetOwnedLocally, "NetOwnedLocally");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetStandIn, "NetStandIn");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetAwaitsCommand, "NetAwaitsCommand");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetSwitchPhase, "NetSwitchPhase");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetSwitch, "NetSwitch");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetPredicted, "NetPredicted");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetPredictedSpawn, "NetPredictedSpawn");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::Simulated, "Simulated");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetAutoCommandTarget, "NetAutoCommandTarget");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetInterpolationDelay, "NetInterpolationDelay");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetImportance, "NetImportance");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetAlwaysRelevant, "NetAlwaysRelevant");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetRelevanceRadius, "NetRelevanceRadius");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetCarrier, "NetCarrier");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::DrawnBetweenSteps, "DrawnBetweenSteps");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetEventSource, "NetEventSource");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetEventTarget, "NetEventTarget");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetTime, "NetTime");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetTickRate, "NetTickRate");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetWorldInfo, "NetWorldInfo");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetDriver, "NetDriver");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetRelevancy, "NetRelevancy");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetProtocolVersion, "NetProtocolVersion");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetSendSettings, "NetSendSettings");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetSeesAll, "NetSeesAll");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetExtrapolation, "NetExtrapolation");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetPriorityEntry, "NetPriorityEntry");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetConnectionPriority, "NetConnectionPriority");

JAGE_FP_STRICT_END
