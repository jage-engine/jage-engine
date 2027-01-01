// The events and marks of a hosted server, and a client that follows them (manual 33).
#include "jage/persist/server_events.hpp"

#include <climits>
#include <memory>

#include "jage/core/diagnostics.hpp"
#include "jage/net/token.hpp"
#include "jage/replication/session.hpp"

namespace jage::persist {
namespace {

sim::System follow_system(std::string_view name, void (*fn)(ecs::World&, const sim::Tick&, void*), void* user) {
    sim::System s = sim::declared(name);
    s.main = fn;
    s.user = user;
    return s;
}

void follow_handover_events(ecs::World&, const sim::Tick&, void* user) {
    auto* s = static_cast<replication::Session*>(user);
    replication::ClientReplication* c = s->client();
    if (c == nullptr) return;
    for (const replication::ReceivedEvent& e : c->received()) {
        if (e.earlier_connection || e.type != ecs::type_id<ZoneHandover>() || e.value.size() < sizeof(ZoneHandover)) continue;
        const auto* h = reinterpret_cast<const ZoneHandover*>(e.value.data());
        const std::vector<std::uint8_t> b = payload_bytes(h->bytes);
        if (b.size() < net::kConnectTokenBytes) continue;
        const std::vector<std::uint8_t> token(b.begin(), b.begin() + net::kConnectTokenBytes);
        const std::string endpoint(b.begin() + net::kConnectTokenBytes, b.end());
        core::emit(core::Severity::Info, "persist", "handed over to " + endpoint + ": reconnecting");
        std::string error;
        if (!s->switch_server(endpoint, token, error, replication::NetTick{h->tick})) core::emit(core::Severity::Error, "persist", "the handover's connect failed: " + error);
        return;
    }
}

struct LiveFollow {
    replication::Session* session = nullptr;
    LiveWorld* live = nullptr;
};

void follow_edit_events(ecs::World&, const sim::Tick&, void* user) {
    auto* f = static_cast<LiveFollow*>(user);
    replication::ClientReplication* c = f->session->client();
    if (c == nullptr) return;
    for (const replication::ReceivedEvent& e : c->received()) {
        if (e.earlier_connection || e.type != ecs::type_id<LiveEdit>() || e.value.size() < sizeof(LiveEdit)) continue;
        const auto* le = reinterpret_cast<const LiveEdit*>(e.value.data());
        const std::vector<std::uint8_t> b = payload_bytes(le->bytes);
        Edit edit;
        std::string error;
        if (!parse_live_edit_bytes(b, edit, error)) continue;
        (void)f->live->receive(edit, error);
    }
}

}  // namespace

bool parse_live_edit_bytes(std::span<const std::uint8_t> b, Edit& out, std::string& error) {
    std::size_t at = 0;
    std::uint64_t n = 0;
    int shift = 0;
    bool ended = false;
    while (at < b.size() && shift < 63) {
        const std::uint8_t x = b[at++];
        n |= static_cast<std::uint64_t>(x & 0x7F) << shift;
        shift += 7;
        if ((x & 0x80) == 0) { ended = true; break; }
    }
    if (!ended || n == 0 || n > 128 || n > b.size() - at) { error = "the edit names no chunk"; return false; }
    const std::size_t len = static_cast<std::size_t>(n);
    if (!decode_edit(std::string_view(reinterpret_cast<const char*>(b.data() + at + len), b.size() - at - len), out, error)) return false;
    out.chunk.assign(reinterpret_cast<const char*>(b.data() + at), len);
    return true;
}

std::vector<std::uint8_t> live_edit_bytes(const Edit& e) {
    std::vector<std::uint8_t> b;
    std::uint64_t n = e.chunk.size();
    while (n >= 0x80) { b.push_back(static_cast<std::uint8_t>((n & 0x7F) | 0x80)); n >>= 7; }
    b.push_back(static_cast<std::uint8_t>(n));
    b.insert(b.end(), e.chunk.begin(), e.chunk.end());
    const std::string enc = encode_edit(e);
    b.insert(b.end(), enc.begin(), enc.end());
    return b;
}

std::string_view zone_handover_kind_name(ZoneHandoverKind kind) noexcept {
    switch (kind) {
    case ZoneHandoverKind::Border: return "border";
    case ZoneHandoverKind::Teleport: return "teleport";
    case ZoneHandoverKind::Departure: return "departure";
    case ZoneHandoverKind::Resurrection: return "resurrection";
    }
    return "unknown";
}

std::string_view zone_handover_code_name(ZoneHandoverCode code) noexcept {
    switch (code) {
    case ZoneHandoverCode::Ok: return "ok";
    case ZoneHandoverCode::BadRequest: return "bad_request";
    case ZoneHandoverCode::UnknownZone: return "unknown_zone";
    case ZoneHandoverCode::SameZone: return "same_zone";
    case ZoneHandoverCode::NoZoneMap: return "no_zone_map";
    case ZoneHandoverCode::PoseOutsideZone: return "pose_outside_zone";
    case ZoneHandoverCode::NotInChunk: return "not_in_chunk";
    case ZoneHandoverCode::NotInPlay: return "not_in_play";
    case ZoneHandoverCode::NoBody: return "no_body";
    case ZoneHandoverCode::Busy: return "busy";
    case ZoneHandoverCode::WrongThread: return "wrong_thread";
    case ZoneHandoverCode::StoreStalled: return "store_stalled";
    case ZoneHandoverCode::NoBackend: return "no_backend";
    case ZoneHandoverCode::WorldNotSettled: return "world_not_settled";
    case ZoneHandoverCode::Draining: return "draining";
    case ZoneHandoverCode::NotSynced: return "not_synced";
    case ZoneHandoverCode::Refused: return "refused";
    case ZoneHandoverCode::Backend: return "backend";
    case ZoneHandoverCode::Cancelled: return "cancelled";
    case ZoneHandoverCode::CarriedState: return "carried_state";
    case ZoneHandoverCode::Forbidden: return "forbidden";
    case ZoneHandoverCode::NoWebEndpoint: return "no_web_endpoint";
    }
    return "unknown";
}

std::string_view zone_refusal_name(ZoneRefusalCode code) noexcept {
    switch (code) {
    case ZoneRefusalCode::ContentMissing: return "content_missing";
    case ZoneRefusalCode::EarlierSession: return "earlier_session";
    case ZoneRefusalCode::Backend: return "backend";
    case ZoneRefusalCode::ContentBehind: return "content_behind";
    case ZoneRefusalCode::ContentAhead: return "content_ahead";
    case ZoneRefusalCode::WorldMismatch: return "world_mismatch";
    case ZoneRefusalCode::NoRelease: return "no_release";
    case ZoneRefusalCode::LoggedInElsewhere: return "logged_in_elsewhere";
    case ZoneRefusalCode::RecordUnreadable: return "record_unreadable";
    case ZoneRefusalCode::StoreStalled: return "store_stalled";
    case ZoneRefusalCode::WorldRefused: return "world_refused";
    case ZoneRefusalCode::MovedElsewhere: return "moved_elsewhere";
    }
    static constexpr std::string_view kReserved[] = {"reserved_13", "reserved_14", "reserved_15"};
    static constexpr std::string_view kGame[] = {"game_16", "game_17", "game_18", "game_19", "game_20", "game_21", "game_22", "game_23"};
    const auto value = static_cast<std::uint16_t>(code);
    if (value == 0) return "none";
    if (value >= 13 && value <= 15) return kReserved[value - 13];
    if (value >= 16 && value <= 23) return kGame[value - 16];
    return "out_of_range";
}

bool zone_refusal(replication::ClientReplication& client, ZoneRefusalCode& code, std::string& text) { return zone_refusal(client.received(), code, text); }

bool zone_refusal(std::span<const replication::ReceivedEvent> events, ZoneRefusalCode& code, std::string& text) {
    for (const replication::ReceivedEvent& e : events) {
        if (e.earlier_connection || e.type != ecs::type_id<ZoneRefusal>() || e.value.size() < sizeof(ZoneRefusal)) continue;
        const auto* r = reinterpret_cast<const ZoneRefusal*>(e.value.data());
        code = static_cast<ZoneRefusalCode>(r->code);
        const std::vector<std::uint8_t> bytes = payload_bytes(r->text);
        text.assign(bytes.begin(), bytes.end());
        return true;
    }
    return false;
}

void follow_handovers(replication::Session& client) {
    (void)client.simulation().add(follow_system("persist.zone.follow", &follow_handover_events, &client));
}

void follow_live_edits(replication::Session& client, LiveWorld& live) {
    auto f = std::make_shared<LiveFollow>();
    f->session = &client;
    f->live = &live;
    (void)client.simulation().add(follow_system("persist.live.follow", &follow_edit_events, f.get()));
    client.attach(std::move(f));
}

}  // namespace jage::persist

using NetByte = jage::persist::NetByte;
using LiveEdit = jage::persist::LiveEdit;
using GmEdit = jage::persist::GmEdit;
using ZoneHandover = jage::persist::ZoneHandover;
using ZoneHandoverRefused = jage::persist::ZoneHandoverRefused;
using ZoneRefusal = jage::persist::ZoneRefusal;
using ZoneNotice = jage::persist::ZoneNotice;
using PersistentActor = jage::persist::PersistentActor;
using ZoneLinger = jage::persist::ZoneLinger;
using ZoneLeaveAtOnce = jage::persist::ZoneLeaveAtOnce;
using ZoneLeaving = jage::persist::ZoneLeaving;
using ZoneUnconfirmed = jage::persist::ZoneUnconfirmed;
using ZoneRecord = jage::persist::ZoneRecord;
using ZoneChunkObject = jage::persist::ZoneChunkObject;
using ZoneDrainNotice = jage::persist::ZoneDrainNotice;
using ZoneRefusalCode = jage::persist::ZoneRefusalCode;
#define JAGE_ZONE_CODE(name) {#name, static_cast<std::int64_t>(ZoneRefusalCode::name)}
JAGE_ENUM(ZoneRefusalCode, JAGE_ZONE_CODE(ContentMissing), JAGE_ZONE_CODE(EarlierSession), JAGE_ZONE_CODE(Backend), JAGE_ZONE_CODE(ContentBehind), JAGE_ZONE_CODE(ContentAhead),
          JAGE_ZONE_CODE(WorldMismatch), JAGE_ZONE_CODE(NoRelease), JAGE_ZONE_CODE(LoggedInElsewhere), JAGE_ZONE_CODE(RecordUnreadable), JAGE_ZONE_CODE(StoreStalled), JAGE_ZONE_CODE(WorldRefused), JAGE_ZONE_CODE(MovedElsewhere));
#undef JAGE_ZONE_CODE

JAGE_COMPONENT_IMPL(PersistentActor, 1) {
    b.engine_owned();
    JAGE_FIELD(character).read_only().doc("the character whose record this body is");
    JAGE_FIELD(account).read_only().doc("the account that plays it");
}
JAGE_COMPONENT_IMPL(ZoneLinger, 2) { JAGE_FIELD(until).read_only().doc("the simulation step when the body is marked to leave unless its character logs in again"); }
// Version 1 held monotonic wall-clock seconds, which have no step equivalent; 0 ends the linger at the next cleanup.
JAGE_MIGRATION(ZoneLinger, 1)(jage::core::json::Value& o) { o.set("until", jage::core::json::Value(std::uint64_t{0})); }
JAGE_COMPONENT_IMPL(ZoneLeaveAtOnce, 1) {}
JAGE_COMPONENT_IMPL(ZoneLeaving, 1) {
    b.engine_owned();
    JAGE_FIELD(connection).read_only().doc("the connection the body left from; another owner by the next tick keeps the body");
}
JAGE_COMPONENT_IMPL(ZoneUnconfirmed, 1) { b.engine_owned(); }
JAGE_COMPONENT_IMPL(ZoneRecord, 1) {
    b.not_saved();
    JAGE_FIELD(key).doc("the record's name under world/: 1 to 128 bytes of letters, digits and _-./; the same key finds it after a restart");
}
JAGE_COMPONENT_IMPL(ZoneChunkObject, 1) {
    b.not_saved();
    b.doc("marks a run-time spawned entity or a promoted static for the server to adopt into its activated chunk's state each step and before every capture and chunk deactivation");
}
JAGE_COMPONENT_IMPL(ZoneDrainNotice, 1) {
    JAGE_FIELD(source).read_only().doc("what asked the server to end while the game prepares: signal, or the name whoever hosts the server gives");
}
JAGE_STRUCT_IMPL(NetByte, 1) { JAGE_FIELD(value).replicated().doc("one byte"); }
JAGE_EVENT_IMPL(LiveEdit, 1) {
    b.route(jage::schema::EventRoute::ServerToClients);
    b.doc("a live edit of a chunk's journal: the chunk and the encoded edit");
    JAGE_FIELD(bytes);
}
JAGE_EVENT_IMPL(ZoneHandover, 4) {
    b.route(jage::schema::EventRoute::ServerToOwner);
    b.doc("the body went to another zone: the destination's connect token and its endpoint, then how the handover started, the zone, and the pose it arrives at");
    JAGE_FIELD(bytes);
    JAGE_FIELD(kind).doc("how the handover started: 0 the border, 1 teleport, 2 departure, 3 resurrection");
    JAGE_FIELD(zone).doc("the destination zone's id");
    JAGE_FIELD(chunk).doc("the graph chunk of a region-local pose, empty for an exterior one");
    JAGE_FIELD(position).doc("where the body arrives, in the world's coordinates");
    JAGE_FIELD(rotation).doc("how it faces there");
    JAGE_FIELD(tick).doc("a border crossing: the tick the travelling record is of; the client's commands after it go to the destination, 0 for every other kind");
}
JAGE_EVENT_IMPL(ZoneHandoverRefused, 1) {
    b.route(jage::schema::EventRoute::ServerToOwner);
    b.doc("a handover of the owner's body ended without a grant: the body plays on in this zone");
    JAGE_FIELD(kind).doc("how the handover started: 0 the border, 1 teleport, 2 departure, 3 resurrection");
    JAGE_FIELD(code).doc("15 not_synced, 16 refused (the service's code in service), 17 backend, 21 no_web_endpoint");
    JAGE_FIELD(zone).doc("the destination it was meant for");
    JAGE_FIELD(service).doc("the service's error code, empty without one");
}
JAGE_EVENT_IMPL(GmEdit, 1) {
    b.route(jage::schema::EventRoute::ClientToServer);
    b.doc("a game master's live edit of a chunk: a server takes it only from a connection whose token carries the game-master claim");
    JAGE_FIELD(bytes);
}
JAGE_EVENT_IMPL(ZoneRefusal, 1) {
    b.route(jage::schema::EventRoute::ServerToClients);
    b.doc("why the server refused this client's admission: a ZoneRefusalCode and a text for the player, before the connection closes");
    JAGE_FIELD(code);
    JAGE_FIELD(text);
}
JAGE_EVENT_IMPL(ZoneNotice, 1) {
    b.route(jage::schema::EventRoute::ServerToClients);
    b.doc("a notice for every player, such as the maintenance broadcast before a restart");
    JAGE_FIELD(text);
}

JAGE_SYSTEM("persist.zone.follow", "persist") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 4).doc("client: a handover from its server reconnects with the destination's token");
}
JAGE_SYSTEM("persist.live.follow", "persist") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 4).doc("client: the live edits its server sends apply to its chunks in sequence");
}
