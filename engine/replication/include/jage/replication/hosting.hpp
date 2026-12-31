#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/net/token.hpp"
#include "jage/net/transport.hpp"
#include "jage/replication/components.hpp"
#include "jage/schema/schema.hpp"

// Hosting (manual 29): hosted servers with admission, joined clients, the claims of a connect token.
namespace jage::replication {

enum class NetActorKind : std::uint8_t { Player = 0, Npc = 1 };

// The claims an account service seals into a connect token's user data: net::TokenClaims' layout.
struct NetTicket {
    std::uint64_t account = 0;
    std::uint64_t character = 0;
    std::uint32_t flags = 0;         // kTicketGameMaster
    std::uint32_t claim = 0;         // the number of the character's holder the ticket was issued under, 0 for none
};
constexpr std::uint32_t kTicketGameMaster = net::kClaimGameMaster;

// A connection asks to be admitted: an entity with this and NetEventSource, created once per connection of a hosted server.
struct NetAdmission {
    std::uint64_t client_id = 0;     // from the connect token
    NetTicket ticket{};              // empty: a guest of a local host (no account service sealed claims)
};
// On a connection whose token carried claims: what the account service vouched for.
struct NetAccount {
    std::uint64_t account = 0;
    std::uint64_t character = 0;
    bool game_master = false;
};
// A hosted server world: its name and the port its first link listens on.
struct NetServerInfo {
    schema::StringId name{};
    std::uint16_t port = 0;
};
struct NetListening {
    std::uint16_t port = 0;          // a link accepts connections
};
// The identity of a body: what persistence and logs know it by, and whether a connection or the server owns it.
struct NetActor {
    schema::StringId id{};
    NetActorKind kind = NetActorKind::Player;
};
// The prefab the default admission spawns for an admitted connection, owned by it.
struct NetPlayerPrefab {
    schema::EntityRef prefab{};
};
struct NetJoin {};                   // a joined client: in game once welcomed, its command target its own player actor

[[nodiscard]] NetTicket ticket_of(std::span<const std::uint8_t> user_data) noexcept;
void write_ticket(const NetTicket& ticket, std::span<std::uint8_t, net::kUserDataBytes> user_data) noexcept;
[[nodiscard]] inline bool empty(const NetTicket& t) noexcept { return t.account == 0 && t.character == 0 && t.flags == 0; }

struct SessionOptions;
struct HostedLimits {
    std::int64_t command_rate = 0, unreliable_rate = 0, reliable_rate = 0, reliable_burst = 0, max_events_per_tick = 0, away_seconds = 0;
    [[nodiscard]] bool apply(SessionOptions& options, std::string& error) const;
};

[[nodiscard]] bool public_address(std::string_view text, net::Address& address);

enum class EnvironmentKey : std::uint8_t { Unset, Read, Invalid };
// JAGE_TOKEN_KEY (64 hex digits) and JAGE_TOKEN_KEY_ID (0 to 254, net::kDefaultTokenKeyId when unset); Invalid names the fault in error.
[[nodiscard]] EnvironmentKey environment_token_key(net::TokenKey& out, std::string& error);
// A connect token for one server with the ticket's claims, sealed with `key`, valid 1 to net::kMaxTokenExpireSeconds; false with the reason in error.
[[nodiscard]] bool issue_ticket(const net::TokenKey& key, const net::Address& server, const NetTicket& ticket, std::uint32_t expire_seconds,
                                std::span<std::uint8_t, net::kConnectTokenBytes> out, std::string& error);

class Session;
// A server session hosted: approval, admission requests, NetServerInfo, NetListening; false for a client.
bool host(Session& server, std::string_view name);
// A client session becomes a joined one (NetJoin); connect it as usual. False for a server session.
bool join(Session& client);

}  // namespace jage::replication

JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetTicket, "NetTicket");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetAdmission, "NetAdmission");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetAccount, "NetAccount");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetServerInfo, "NetServerInfo");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetListening, "NetListening");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetActor, "NetActor");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetPlayerPrefab, "NetPlayerPrefab");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetJoin, "NetJoin");
