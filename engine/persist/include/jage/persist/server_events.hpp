#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/persist/journal.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::replication { class Session; class ClientReplication; struct ReceivedEvent; }

// What a hosted server and its clients share: the events on the wire, the marks on a player's body, the client's side of a handover (manual 33).
namespace jage::persist {

// A player's body that persists: its character's record is written on disconnect, on drain and every autosave interval.
struct PersistentActor {
    std::uint64_t character = 0;
    std::uint64_t account = 0;
};
// A player's body whose connection was lost: it stays, owned by nobody, until simulation step `until` or a login of its character.
struct ZoneLinger {
    std::uint64_t until = 0;
};
// A body that leaves with the next step when its connection goes (a game master's, one crossing to another zone; a killed lingering body).
struct ZoneLeaveAtOnce {};
// A body the disconnect cleanup removes at its next run: every system of this step still sees it.
struct ZoneLeaving {
    std::int32_t connection = 0;  // the owner it left from; 0 for a linger's end
};
// A body the service behind the server may have given to another one: it plays on, but a game moves nothing onto it or off it until the mark goes.
struct ZoneUnconfirmed {};
// A world entity with a record of its own under world/<key>: who hosts the server stores it and gives it back once per process.
struct ZoneRecord {
    schema::StringId key{};
};
// Marks a run-time spawned entity (or a promoted static) for the server to adopt into its activated chunk's state each step
// and before every capture and chunk deactivation (manual 33, "Hosted server").
struct ZoneChunkObject {};
struct ZoneDrainNotice {
    schema::StringId source{};
};
// One byte of an event's payload: replication carries buffers of structs.
struct NetByte {
    std::uint8_t value = 0;
};
// A live edit of a chunk's journal, server to clients: the chunk's name and the encoded edit, at most this long.
constexpr std::uint32_t kLiveEditBytes = 4096;
struct LiveEdit {
    schema::Buffer<NetByte, kLiveEditBytes> bytes;
};
// A game master's live edit, client to server: the chunk's name and the encoded edit, laid out as LiveEdit carries them.
struct GmEdit {
    schema::Buffer<NetByte, kLiveEditBytes> bytes;
};
// The bytes a client sends as a GmEdit and a LiveEdit carries: the chunk's name and the encoded edit.
[[nodiscard]] std::vector<std::uint8_t> live_edit_bytes(const Edit& e);
[[nodiscard]] bool parse_live_edit_bytes(std::span<const std::uint8_t> bytes, Edit& out, std::string& error);

// How a handover started: by where the body stands, or by game code (manual 33, "Handover on the client").
enum class ZoneHandoverKind : std::uint8_t { Border = 0, Teleport = 1, Departure = 2, Resurrection = 3 };
[[nodiscard]] std::string_view zone_handover_kind_name(ZoneHandoverKind kind) noexcept;
// How a handover ended: ok, or why its body stayed. An event to a client carries NotSynced to Cancelled, or NoWebEndpoint.
enum class ZoneHandoverCode : std::uint16_t {
    Ok = 0,
    BadRequest = 1,       // a pose that is not finite, a rotation that is no unit quaternion, kind Border or unknown
    UnknownZone = 2,      // the zone is not known
    SameZone = 3,         // the zone is this one; the game sets the pose itself
    NoZoneMap = 4,        // the server knows no other zone
    PoseOutsideZone = 5,  // the pose lies outside the zone, or a departure names a chunk
    NotInChunk = 6,       // a departure whose body stands in no graph chunk
    NotInPlay = 7,        // a teleport or departure of a disabled body
    NoBody = 8,           // no persistent body of the character under a live connection
    Busy = 9,             // the body is leaving, lingering, in a try or handed
    WrongThread = 10,     // off the server's thread or inside a system's chunk call
    StoreStalled = 11,    // the server's store is stalled
    NoBackend = 12,       // no service that hands characters over
    WorldNotSettled = 13, // the server still loads its world
    Draining = 14,        // the server is about to end
    NotSynced = 15,  // the server's own store did not sync in time
    Refused = 16,    // the service refused it: its code names why
    Backend = 17,    // the service did not answer
    Cancelled = 18,  // the body went during the try
    Forbidden = 19,  // the caller may not hand characters over
    CarriedState = 20,    // the state of the travelling body could not be carried
    NoWebEndpoint = 21,   // the player is in a browser and the other server names no endpoint for pages
};
[[nodiscard]] std::string_view zone_handover_code_name(ZoneHandoverCode code) noexcept;

// The server hands the owner's body to another zone: the connect token of the destination and its endpoint, then where it goes.
struct ZoneHandover {
    schema::Buffer<NetByte, 1280> bytes;
    std::uint8_t kind = 0;               // ZoneHandoverKind
    schema::Buffer<NetByte, 64> zone;    // the destination zone's id
    schema::Buffer<NetByte, 128> chunk;  // the graph chunk of a region-local pose, empty for an exterior one
    schema::Vec3d position{};
    schema::Quat rotation{};
    std::uint32_t tick = 0;              // a border crossing: this zone's tick the travelling record is of, for switch_server's `from`
};
// A handover of the owner's body ended without a grant: the body plays on here.
struct ZoneHandoverRefused {
    std::uint8_t kind = 0;               // ZoneHandoverKind
    std::uint16_t code = 0;              // ZoneHandoverCode
    schema::Buffer<NetByte, 64> zone;    // the destination it was meant for
    schema::Buffer<NetByte, 64> service; // the service's error code, empty without one
};
// A notice for every player (the maintenance broadcast before a restart).
struct ZoneNotice {
    schema::Buffer<NetByte, 512> text;
};
// Why a server refused an admission: the code the game branches on, sent with its text before the connection closes.
enum class ZoneRefusalCode : std::uint16_t {
    ContentMissing = 1,   // the server lacks packages of its own content release
    EarlierSession = 2,   // the character's earlier session did not end
    Backend = 3,          // the service behind the server did not hand out the character's record
    ContentBehind = 4,    // the client did not take the server's release in release_wait_seconds
    ContentAhead = 5,     // the client runs a newer release than the server, still after release_wait_seconds
    WorldMismatch = 6,    // the client runs the server's release sequence of another world
    NoRelease = 7,        // the client never named its release
    LoggedInElsewhere = 8,  // not a refusal: the close of an admitted connection whose character logged in again
    RecordUnreadable = 9,   // the character's record does not read in this build; it stays as it is. A game's own codes are 16 to 23
    StoreStalled = 10,      // the server's store has written nothing for too long; a login that finds its lingering body is admitted
    WorldRefused = 11,      // the server's stored world does not fit this build; admissions are refused while it exits
    MovedElsewhere = 12,    // not a refusal: the close of a connection whose character another server holds; its next login goes there
};
// Every code has a name: the enumerators', none (0), reserved_13 to reserved_15, game_16 to game_23, out_of_range past them.
[[nodiscard]] std::string_view zone_refusal_name(ZoneRefusalCode code) noexcept;
struct ZoneRefusal {
    std::uint16_t code = 0;
    schema::Buffer<NetByte, 256> text;
};
// The refusal a client's last receive holds, if any: its code and its text.
[[nodiscard]] bool zone_refusal(replication::ClientReplication& client, ZoneRefusalCode& code, std::string& text);
[[nodiscard]] bool zone_refusal(std::span<const replication::ReceivedEvent> events, ZoneRefusalCode& code, std::string& text);  // a session's whole update

// The bytes of an event payload and back.
template <std::uint32_t N> [[nodiscard]] std::vector<std::uint8_t> payload_bytes(const schema::Buffer<NetByte, N>& b) {
    std::vector<std::uint8_t> out;
    out.reserve(b.size());
    for (const NetByte& x : b) out.push_back(x.value);
    return out;
}
template <std::uint32_t N> void set_payload(schema::Buffer<NetByte, N>& b, std::span<const std::uint8_t> bytes) {
    b.clear();
    for (const std::uint8_t x : bytes) b.push_back(NetByte{x});
}

// A client follows its server's handover: it reconnects with the destination's token (C++ clients; the C# surface does the same in Sessions).
void follow_handovers(replication::Session& client);
// A client applies the live edits its server sends to the chunks it loaded.
void follow_live_edits(replication::Session& client, LiveWorld& live);

}  // namespace jage::persist

JAGE_SCHEMA_TRAITS_NAMED(jage::persist::PersistentActor, "PersistentActor");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneLinger, "ZoneLinger");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneLeaveAtOnce, "ZoneLeaveAtOnce");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneLeaving, "ZoneLeaving");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneUnconfirmed, "ZoneUnconfirmed");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneRecord, "ZoneRecord");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneChunkObject, "ZoneChunkObject");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneDrainNotice, "ZoneDrainNotice");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::NetByte, "NetByte");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::LiveEdit, "LiveEdit");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneHandover, "ZoneHandover");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneHandoverRefused, "ZoneHandoverRefused");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneNotice, "ZoneNotice");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneRefusal, "ZoneRefusal");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::GmEdit, "GmEdit");

JAGE_FP_STRICT_END
