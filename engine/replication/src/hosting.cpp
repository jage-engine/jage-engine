// Hosting (manual 29): hosted servers with admission, joined clients, the ticket of a connect token, and their script ABI functions.
#include "jage/replication/hosting.hpp"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::replication {
namespace {

ecs::Entity first(ecs::Query& q) {
    ecs::Entity found{};
    q.each_chunk([&](ecs::ChunkView& v) {
        if (found.id() == 0 && v.count > 0) found = v.entities()[0];
    });
    return found;
}

struct Hosted {
    Session* session = nullptr;
    std::unordered_set<std::uint64_t> seen;
    std::unique_ptr<ecs::Query> connections, requests, prefab, listening;
};

// Input, after the receive: one admission request per new connection, NetListening once a link listens.
void admission(ecs::World& w, const sim::Tick&, void* user) {
    auto& h = *static_cast<Hosted*>(user);
    const net::Address at = h.session->listen_address();
    if (at.valid() && h.listening->entity_count() == 0) {
        const ecs::Entity e = w.create<NetListening>();
        w.get<NetListening>(e)->port = at.port;
        ecs::Query info(w, ecs::QueryDesc{{ecs::type_id<NetServerInfo>()}, {}, {}, {}, false});
        if (const ecs::Entity i = first(info); i.id() != 0) w.get<NetServerInfo>(i)->port = at.port;
    }
    const ServerReplication* server = h.session->server();
    std::vector<std::pair<ecs::Entity, NetTicket>> fresh;
    std::unordered_set<std::uint64_t> live;
    h.connections->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto tickets = v.get_read<NetTicket>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            live.insert(ids[i].id());
            // no admission before the client's protocol version matched
            if (server != nullptr && !server->version_matched(ids[i])) continue;
            if (h.seen.insert(ids[i].id()).second) fresh.emplace_back(ids[i], tickets[i]);
        }
    });
    std::erase_if(h.seen, [&](std::uint64_t id) { return !live.contains(id); });
    for (const auto& [connection, ticket] : fresh) {
        const ecs::Entity r = w.create<NetAdmission, NetEventSource>();
        NetAdmission* a = w.get<NetAdmission>(r);
        a->client_id = w.get_read<NetConnection>(connection)->client_id;
        a->ticket = ticket;
        w.get<NetEventSource>(r)->connection = schema::EntityRef{connection.id()};
        if (empty(ticket)) continue;
        w.add(connection, ecs::type_id<NetAccount>());
        *w.get<NetAccount>(connection) = NetAccount{ticket.account, ticket.character, (ticket.flags & kTicketGameMaster) != 0};
    }
}

// LateSimulation, before the send: a request the game left is approved and gets the player prefab, owned by its connection.
void admit(ecs::World& w, const sim::Tick&, void* user) {
    auto& h = *static_cast<Hosted*>(user);
    std::vector<std::pair<ecs::Entity, ecs::Entity>> left;
    h.requests->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto from = v.get_read<NetEventSource>();
        for (std::uint32_t i = 0; i < v.count; ++i) left.emplace_back(ids[i], ecs::Entity::from_id(from[i].connection.id));
    });
    if (left.empty()) return;
    ecs::Entity prefab{};
    if (const ecs::Entity p = first(*h.prefab); p.id() != 0) prefab = ecs::Entity::from_id(w.get_read<NetPlayerPrefab>(p)->prefab.id);
    const NetGhostPrefab* marker = w.alive(prefab) ? w.get_read<NetGhostPrefab>(prefab) : nullptr;
    const std::uint64_t type = marker != nullptr ? marker->type : 0;
    ServerReplication* server = h.session->server();
    for (const auto& [request, connection] : left) {
        const NetAdmission admission = *w.get_read<NetAdmission>(request);
        w.destroy(request);
        if (!w.alive(connection)) continue;
        w.add(connection, ecs::type_id<NetApproved>());
        if (type == 0) continue;
        const std::int32_t owner = w.get_read<NetConnectionId>(connection)->value;
        const ecs::Entity body = server->spawn(type, owner);
        if (!w.alive(body)) continue;
        w.add(body, ecs::type_id<NetActor>());
        const std::uint64_t who = admission.ticket.character != 0 ? admission.ticket.character : admission.client_id;
        *w.get<NetActor>(body) = NetActor{schema::intern("player-" + std::to_string(who)), NetActorKind::Player};
        w.get<NetCommandTarget>(connection)->target = schema::EntityRef{body.id()};
    }
}

struct Joined {
    Session* session = nullptr;
    std::unique_ptr<ecs::Query> actors;
};

// Input, after the receive: in game once welcomed; the command target is the client's own player actor.
void joined(ecs::World& w, const sim::Tick&, void* user) {
    auto& j = *static_cast<Joined*>(user);
    const ecs::Entity c = j.session->client()->connection();
    if (!w.alive(c) || !w.has<NetConnectionId>(c)) return;
    // a lost connection stays out of the game until a server welcomes it again
    const NetConnection* nc = w.get_read<NetConnection>(c);
    if (nc == nullptr || nc->state == NetLinkState::Disconnected) return;
    if (!w.has<NetInGame>(c)) w.add(c, ecs::type_id<NetInGame>());
    NetCommandTarget* t = w.get<NetCommandTarget>(c);
    if (t == nullptr || (t->target.id != 0 && w.alive(ecs::Entity::from_id(t->target.id)))) return;
    j.actors->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto actors = v.get_read<NetActor>();
        for (std::uint32_t i = 0; i < v.count && t->target.id == 0; ++i)
            if (actors[i].kind == NetActorKind::Player) t->target = schema::EntityRef{ids[i].id()};
    });
}

sim::System system(std::string_view name, void (*fn)(ecs::World&, const sim::Tick&, void*), void* user) {
    sim::System s = sim::declared(name);
    s.main = fn;
    s.user = user;
    return s;
}

}  // namespace

NetTicket ticket_of(std::span<const std::uint8_t> d) noexcept {
    const net::TokenClaims c = net::read_claims(d);
    return NetTicket{c.account, c.character, c.flags, c.claim};
}

void write_ticket(const NetTicket& t, std::span<std::uint8_t, net::kUserDataBytes> d) noexcept { net::write_claims(net::TokenClaims{t.account, t.character, t.flags, {}, t.claim}, d); }

bool HostedLimits::apply(SessionOptions& options, std::string& error) const {
    auto set = [&](std::string_view name, std::int64_t value, std::uint32_t minimum, std::uint32_t& field, std::int64_t maximum = INT32_MAX) {
        if (value == 0) return true;
        if (value < minimum || value > maximum) {
            error = std::string(name) + " must be 0 (default) or " + std::to_string(minimum) + " to " + std::to_string(maximum);
            return false;
        }
        field = static_cast<std::uint32_t>(value);
        return true;
    };
    return set("CommandRate", command_rate, options.hz, options.receive.command_rate) &&
           set("UnreliableRate", unreliable_rate, 1, options.receive.unreliable_rate) &&
           set("ReliableRate", reliable_rate, 4, options.receive.reliable_rate) &&
           set("ReliableBurst", reliable_burst, 4, options.receive.reliable_burst) &&
           set("MaxEventsPerTick", max_events_per_tick, 2, options.server.max_events_per_tick) &&
           set("AwaySeconds", away_seconds, 1, options.away_seconds, net::kAwaySeconds);
}

bool public_address(std::string_view text, net::Address& address) {
    const auto port = text.rfind(':');
    if (port == std::string_view::npos) return false;
    const auto host = text.substr(0, port);
    if (host.starts_with('[')) {
        if (!host.ends_with(']') || !host.contains(':') || host.find_first_not_of("[]0123456789abcdefABCDEF:.") != std::string_view::npos) return false;
    } else if (host.find_first_not_of("0123456789.") != std::string_view::npos || std::count(host.begin(), host.end(), '.') != 3) {
        return false;
    }
    if (!net::parse_address(text, address) || !address.port || address.bytes == net::Address{}.bytes) return false;
    return address.kind == net::Address::Kind::IPv6 || net::to_string(address) == text;
}

EnvironmentKey environment_token_key(net::TokenKey& out, std::string& error) {
    std::string hex, id;
    if (!platform::get_env("JAGE_TOKEN_KEY", hex) || hex.empty()) return EnvironmentKey::Unset;
    bool ok = hex.size() == 2 * out.key.size();
    for (std::size_t i = 0; ok && i < out.key.size(); ++i) {
        unsigned v = 0;
        const auto r = std::from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, v, 16);
        ok = r.ec == std::errc{} && r.ptr == hex.data() + 2 * i + 2;
        out.key[i] = static_cast<std::uint8_t>(v);
    }
    if (!ok) {
        error = "JAGE_TOKEN_KEY is not 64 hex digits";
        return EnvironmentKey::Invalid;
    }
    out.id = net::kDefaultTokenKeyId;
    if (platform::get_env("JAGE_TOKEN_KEY_ID", id) && !id.empty()) {
        unsigned v = 0;
        const auto r = std::from_chars(id.data(), id.data() + id.size(), v);
        // 255 is the process's own issuer (kLocalKeyId)
        if (r.ec != std::errc{} || r.ptr != id.data() + id.size() || v >= kLocalKeyId) {
            error = "JAGE_TOKEN_KEY_ID is not a number from 0 to 254";
            return EnvironmentKey::Invalid;
        }
        out.id = static_cast<std::uint8_t>(v);
    }
    return EnvironmentKey::Read;
}

bool issue_ticket(const net::TokenKey& key, const net::Address& server, const NetTicket& ticket, std::uint32_t expire_seconds, std::span<std::uint8_t, net::kConnectTokenBytes> out,
                  std::string& error) {
    if (!server.valid() || server.kind == net::Address::Kind::Local || server.port == 0) {
        error = "the endpoint is no UDP address with a port";
        return false;
    }
    if (expire_seconds == 0 || expire_seconds > net::kMaxTokenExpireSeconds) {
        error = "an expiry of " + std::to_string(expire_seconds) + " s is outside 1 to " + std::to_string(net::kMaxTokenExpireSeconds) + " s";
        return false;
    }
    net::TokenRequest r;
    r.client_id = (net::random_u64() >> 1) | 1;
    r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
    r.expire_seconds = expire_seconds;
    r.servers = std::span<const net::Address>(&server, 1);
    r.key_id = key.id;
    write_ticket(ticket, r.user_data);
    if (!net::issue_connect_token(key.key, r, out)) {
        error = "the token request was refused";
        return false;
    }
    return true;
}

bool host(Session& s, std::string_view name) {
    if (s.server() == nullptr) return false;
    if (!s.simulation().can_modify_schedule()) {
        core::emit(core::Severity::Error, "replication", "host of " + s.name() + " refused: cannot host from a parallel chunk system or another thread while the simulation is stepping");
        return false;
    }
    ecs::World& w = s.world();
    ecs::Query info(w, ecs::QueryDesc{{ecs::type_id<NetServerInfo>()}, {}, {}, {}, false});
    if (first(info).id() != 0) return true;
    auto h = std::make_shared<Hosted>();
    h->session = &s;
    h->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetTicket>()}, {}, {}, {}, false});
    h->requests = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetAdmission>(), ecs::type_id<NetEventSource>()}, {}, {}, {}, false});
    h->prefab = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetPlayerPrefab>()}, {}, {}, {}, false});
    h->listening = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetListening>()}, {}, {}, {}, false});
    const sim::SystemId admission_id = s.simulation().add(system("net.host.admission", &admission, h.get()));
    if (admission_id == sim::kNoSystem) return false;
    if (s.simulation().add(system("net.host.admit", &admit, h.get())) == sim::kNoSystem) {
        (void)s.simulation().remove(admission_id);
        return false;
    }
    s.server()->set_require_approval(true);
    const ecs::Entity e = w.create<NetServerInfo>();
    w.get<NetServerInfo>(e)->name = schema::intern(name);
    if (s.options().public_addresses.empty()) core::emit(core::Severity::Info, "replication", "connect token server address check is off (no PublicAddresses)");
    s.attach(std::move(h));
    return true;
}

bool join(Session& s) {
    if (s.client() == nullptr) return false;
    if (!s.simulation().can_modify_schedule()) {
        core::emit(core::Severity::Error, "replication", "join of " + s.name() + " refused: cannot join from a parallel chunk system or another thread while the simulation is stepping");
        return false;
    }
    ecs::World& w = s.world();
    ecs::Query marked(w, ecs::QueryDesc{{ecs::type_id<NetJoin>()}, {}, {}, {}, false});
    if (first(marked).id() != 0) return true;
    auto j = std::make_shared<Joined>();
    j->session = &s;
    j->actors = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetActor>(), ecs::type_id<NetOwnedLocally>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, false});
    if (s.simulation().add(system("net.host.join", &joined, j.get())) == sim::kNoSystem) return false;
    (void)w.create<NetJoin>();
    s.attach(std::move(j));
    return true;
}

namespace {

Session* session_at(JageWorld* w) { return w != nullptr ? session_of(scripting::world_of(w)) : nullptr; }

// The part of a name a beacon carries, 64 bytes at most, without half a character at its end.
std::string shown_name(std::string_view name) {
    std::size_t n = std::min<std::size_t>(name.size(), 64);
    while (n < name.size() && n > 0 && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n;
    return std::string(name.substr(0, n));
}

std::int32_t net_server_options(JageWorld* w, const char* json, std::uint32_t length) {
    Session* s = session_at(w);
    core::json::Value options;
    core::json::ParseError error;
    if (s == nullptr || json == nullptr || !core::json::parse({json, length}, options, error)) return 0;
    const auto* slots = options.find("max_clients");
    if (!slots || slots->type() != core::json::Type::Int || slots->as_uint() > UINT16_MAX) {
        core::emit(core::Severity::Error, "replication", "MaxClients must be 0 (64 slots) or 1 to 65535");
        return 0;
    }
    SessionOptions settings;
    if (slots->as_uint()) settings.max_clients = static_cast<std::uint32_t>(slots->as_uint());
    if (const auto* rate = options.find("bandwidth_kbps")) {
        if (rate->type() != core::json::Type::Int || rate->as_uint() > INT32_MAX) {
            core::emit(core::Severity::Error, "replication", "BandwidthKbps takes a non-negative integer up to 2147483647");
            return 0;
        }
        settings.bandwidth_kbps = static_cast<std::uint32_t>(rate->as_uint());
    }
    if (const auto* addresses = options.find("public_addresses")) {
        if (addresses->type() != core::json::Type::Array) return 0;
        for (const auto& value : addresses->as_array()) {
            net::Address address;
            if (!public_address(value.as_string(), address)) {
                core::emit(core::Severity::Error, "replication", "PublicAddresses takes numeric IP:port values with a nonzero port");
                return 0;
            }
            settings.public_addresses.push_back(address);
        }
    }
    if (const auto* web = options.find("web")) {
        const auto port = [&](std::string_view key, std::optional<std::uint16_t>& out) {
            const auto* v = web->find(key);
            if (v == nullptr) return true;
            if (v->type() != core::json::Type::Int || v->as_uint() > UINT16_MAX) return false;
            out = static_cast<std::uint16_t>(v->as_uint());
            return true;
        };
        const auto names = [&](std::string_view key, std::vector<std::string>& out) {
            const auto* v = web->find(key);
            if (v != nullptr && v->type() == core::json::Type::Array)
                for (const auto& name : v->as_array()) out.emplace_back(name.as_string());
        };
        const auto text = [&](std::string_view key, std::string& out) {
            if (const auto* v = web->find(key)) out = v->as_string();
        };
        if (!port("websocket", settings.web.websocket) || !port("webtransport", settings.web.webtransport)) {
            core::emit(core::Severity::Error, "replication", "WebSocketPort and WebTransportPort are 0 (any free port) to 65535");
            return 0;
        }
        names("hosts", settings.web.options.hosts);
        names("origins", settings.web.options.origins);
        names("proxies", settings.web.options.proxies);
        text("websocket_bind", settings.web.websocket_bind);
        text("certificate", settings.web.options.certificate);
        text("certificate_key", settings.web.options.certificate_key);
    }
    if (const auto* lan = options.find("lan")) {
        const auto number = [&](std::string_view key, std::uint64_t most, std::uint32_t& out) {
            const auto* v = lan->find(key);
            if (v == nullptr) return true;
            if (v->type() != core::json::Type::Int || v->as_uint() > most) return false;
            out = static_cast<std::uint32_t>(v->as_uint());
            return true;
        };
        const auto* named = lan->find("name");
        std::uint32_t code = 0, port = 0;
        std::string why;
        if (named == nullptr || named->as_string().empty()) why = "Lan is the name players see and may not be empty";
        else if (!number("join_code", 999999, code) || (code != 0 && code < 100000)) why = "JoinCode takes six digits that do not begin with 0, or 0 for a drawn one";
        else if (!number("discovery_port", UINT16_MAX, port)) why = "DiscoveryPort takes 1 to 65535, or 0 for " + std::to_string(net::kLanDiscoveryPort);
        else if (!settings.public_addresses.empty()) why = "PublicAddresses are for a server that admits the tokens of a service, and a LAN host admits by its join code";
        if (!why.empty()) {
            core::emit(core::Severity::Error, "replication", why);
            return 0;
        }
        settings.lan = true;
        settings.lan_config.name = shown_name(named->as_string());
        settings.lan_config.join_code = code;
        if (port != 0) settings.lan_config.discovery_port = static_cast<std::uint16_t>(port);
    }
    settings.hz = s->options().hz;
    auto limit = [&](std::string_view key) -> std::int64_t {
        const auto* value = options.find(key);
        if (!value) return 0;
        return value->type() == core::json::Type::Int ? value->as_int() : -1;
    };
    const HostedLimits limits{limit("command_rate"), limit("unreliable_rate"), limit("reliable_rate"), limit("reliable_burst"), limit("max_events_per_tick"), limit("away_seconds")};
    std::string why;
    if (!limits.apply(settings, why)) {
        core::emit(core::Severity::Error, "replication", why);
        return 0;
    }
    if (s->configure_host(settings)) return 1;
    core::emit(core::Severity::Error, "replication", "set server options on a server world before it listens");
    return 0;
}

std::int32_t net_host(JageWorld* w, const char* name, std::uint32_t length) {
    Session* s = session_at(w);
    return s != nullptr && host(*s, name != nullptr ? std::string_view(name, length) : std::string_view()) ? 1 : 0;
}

std::int32_t net_join(JageWorld* w) {
    Session* s = session_at(w);
    if (s != nullptr && s->client() != nullptr) s->client()->clear_version_refusal();
    return s != nullptr && join(*s) ? 1 : 0;
}

void fill(JageApi& t) {
    t.net_server_options = &net_server_options;
    t.net_host = &net_host;
    t.net_join = &net_join;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::replication

using NetActorKind = jage::replication::NetActorKind;
using NetTicket = jage::replication::NetTicket;
using NetAdmission = jage::replication::NetAdmission;
using NetAccount = jage::replication::NetAccount;
using NetServerInfo = jage::replication::NetServerInfo;
using NetListening = jage::replication::NetListening;
using NetActor = jage::replication::NetActor;
using NetPlayerPrefab = jage::replication::NetPlayerPrefab;
using NetJoin = jage::replication::NetJoin;

JAGE_ENUM(NetActorKind, {"Player", 0}, {"Npc", 1});
JAGE_COMPONENT_IMPL(NetTicket, 1) {
    JAGE_FIELD(account).doc("the account the service vouched for, 0 for none");
    JAGE_FIELD(character).doc("the character the token was issued for, 0 for none");
    JAGE_FIELD(flags).doc("bit 0: a game master; bits 8 to 15 belong to the game and reach its admission unchanged");
    JAGE_FIELD(claim).doc("the number of the character's holder at the account service the token was issued under, 0 for none");
}
JAGE_COMPONENT_IMPL(NetAdmission, 1) {
    JAGE_FIELD(client_id).read_only().doc("the client id of the connect token");
    JAGE_FIELD(ticket).read_only().doc("the claims of the connect token; empty for a guest of a local host");
}
JAGE_COMPONENT_IMPL(NetAccount, 1) {
    JAGE_FIELD(account).read_only().doc("the account of the connection");
    JAGE_FIELD(character).read_only().doc("the character it plays");
    JAGE_FIELD(game_master).read_only().doc("the account service made it a game master");
}
JAGE_COMPONENT_IMPL(NetServerInfo, 1) {
    JAGE_FIELD(name).read_only().doc("the hosted server's name (the world or area it serves)");
    JAGE_FIELD(port).read_only().doc("the port its first link listens on, 0 before");
}
JAGE_COMPONENT_IMPL(NetListening, 1) { JAGE_FIELD(port).read_only().doc("the port a link accepts connections on"); }
JAGE_COMPONENT_IMPL(NetActor, 1) {
    JAGE_FIELD(id).replicated().doc("what persistence and logs know the body by");
    JAGE_FIELD(kind).replicated().doc("a player's body or a body the server owns");
}
JAGE_COMPONENT_IMPL(NetPlayerPrefab, 1) { JAGE_FIELD(prefab).doc("the ghost prefab an admitted connection gets as its body"); }
JAGE_COMPONENT_IMPL(NetJoin, 1) {}

JAGE_SYSTEM("net.host.admission", "net") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 1).doc("hosted server: an admission request (NetAdmission, NetEventSource) per new connection, NetAccount from its ticket, NetListening once a link listens");
}
JAGE_SYSTEM("net.host.admit", "net") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(INT_MAX - 1).doc("hosted server: approves the requests the game left and spawns NetPlayerPrefab owned by the connection, with its NetActor and command target");
}
JAGE_SYSTEM("net.host.join", "net") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 1).doc("joined client: in game once welcomed; the command target is its own player actor");
}
