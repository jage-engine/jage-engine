#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "jage/net/crypto.hpp"
#include "jage/net/link.hpp"

// Connect tokens (manual 25 "Connect tokens"): the account service seals them after login and entitlement check.
namespace jage::net {

constexpr std::size_t kConnectTokenBytes = 1024;
constexpr std::size_t kSealedPrivateBytes = 512;
constexpr std::size_t kPrivateTokenBytes = kSealedPrivateBytes - kTagBytes;
constexpr std::size_t kUserDataBytes = 256;
constexpr std::size_t kMaxTokenServers = 8;
constexpr std::size_t kAddressBytes = 19;
constexpr std::size_t kVersionBytes = 16;
// a game sets its own, per build; the default changes with every wire format of the transport or replication
inline constexpr std::uint64_t kDefaultProtocolId = 0x4a41'474e'4554'0013ull;
// the FNV-1a 64 of replication's reference snapshots and command messages (replication.wire_format): a format change moves both
inline constexpr std::uint64_t kDefaultProtocolWireHash = 0xe87e'a4a3'1740'cecbull;
inline constexpr std::array<std::uint8_t, kVersionBytes> kProtocolVersion = {'J', 'A', 'G', 'E', '-', 'N', 'E', 'T', ' ', '1'};
// the key id a server admits and an issuer seals with when none is named (JAGE_TOKEN_KEY_ID, --key-id)
inline constexpr std::uint8_t kDefaultTokenKeyId = 1;
// the longest a ticket of claims may stay valid, as the account service's TOKEN_EXPIRE_SECONDS
inline constexpr std::uint32_t kMaxTokenExpireSeconds = 3600;

// The claims an account service seals into the user data (manual 29): little endian, account at byte 0, character at 8, flags at 16,
// the character's claim in the last four.
struct ExternalIdentity {
    std::uint64_t provider = 0;
    std::array<char, 69> subject{};
};
inline constexpr std::uint32_t kClaimUnprotectedPlatform = 2u, kClaimOperatorExemption = 4u;
struct TokenClaims {
    std::uint64_t account = 0;
    std::uint64_t character = 0;
    std::uint32_t flags = 0;
    std::array<ExternalIdentity, 3> identities{};
    std::uint32_t claim = 0;  // the number of the character's holder this ticket was issued under, 0 for none
};
inline constexpr std::uint32_t kClaimGameMaster = 1u;
void write_claims(const TokenClaims& claims, std::span<std::uint8_t, kUserDataBytes> user_data) noexcept;
[[nodiscard]] TokenClaims read_claims(std::span<const std::uint8_t> user_data) noexcept;

// How long a connection outlives its peer's silence, all in this place (manual 25, "Keep-alive, timeouts, disconnect, migration").
inline constexpr std::uint32_t kSilenceSeconds = 10;  // nothing said before: the process or its network is gone; a token may name another time
inline constexpr std::uint32_t kAwaySeconds = 60;     // the peer said that its process may stop (set_away)
inline constexpr std::uint32_t kServerAwaySeconds = 20;  // the same for a client of a server no player hosts, which may set 1 s to kAwaySeconds (ServerConfig::away_seconds)
inline constexpr std::uint32_t kLinkIdleSeconds = kAwaySeconds + 10;  // a WebSocket or QUIC session outlives the wait for a peer that is away
inline constexpr std::uint32_t kStandSeconds = 300;   // the keep-alive thread speaks for an owner that stands no longer than this

struct TokenRequest {
    std::uint64_t protocol_id = kDefaultProtocolId;
    std::uint64_t client_id = 0;
    std::uint64_t now_unix = 0;          // seconds
    std::uint32_t expire_seconds = 30;   // the token connects only before now + this
    std::uint32_t timeout_seconds = kSilenceSeconds;  // silence that ends the connection
    std::span<const Address> servers;    // 1 to 8, tried in order
    std::array<std::uint8_t, kUserDataBytes> user_data{};
    std::uint8_t key_id = 0;             // which token key sealed it, for rotation
};

// What the client reads from the token it received over HTTPS.
struct ConnectToken {
    std::uint64_t protocol_id = 0, create_unix = 0, expire_unix = 0;
    std::uint8_t key_id = 0;
    Nonce nonce{};
    std::uint32_t timeout_seconds = 0;
    std::array<Address, kMaxTokenServers> servers{};
    std::uint8_t server_count = 0;
    Key client_to_server{}, server_to_client{};
    std::array<std::uint8_t, kSealedPrivateBytes> sealed{};
};

// What a server reads from the sealed part once its key opened it.
struct PrivateToken {
    std::uint64_t client_id = 0;
    std::uint32_t timeout_seconds = 0;
    std::array<Address, kMaxTokenServers> servers{};
    std::uint8_t server_count = 0;
    Key client_to_server{}, server_to_client{};
    std::array<std::uint8_t, kUserDataBytes> user_data{};
};

// The issuer's side: random session keys and nonce, sealed with `token_key`; false on a bad request.
[[nodiscard]] bool issue_connect_token(const Key& token_key, const TokenRequest& request, std::span<std::uint8_t, kConnectTokenBytes> out);
// Known-answer tests only: the session keys and nonce given instead of drawn.
struct TokenSecrets {
    Key client_to_server{}, server_to_client{};
    Nonce nonce{};
};
[[nodiscard]] bool issue_connect_token(const Key& token_key, const TokenRequest& request, const TokenSecrets& secrets, std::span<std::uint8_t, kConnectTokenBytes> out);
[[nodiscard]] bool parse_connect_token(std::span<const std::uint8_t> bytes, ConnectToken& out);
// Opens the sealed part; the additional data binds it to the version, protocol id, expiry and key id.
[[nodiscard]] bool open_private_token(const Key& token_key, std::uint64_t protocol_id, std::uint64_t expire_unix, std::uint8_t key_id, const Nonce& nonce,
                                      std::span<const std::uint8_t, kSealedPrivateBytes> sealed, PrivateToken& out);

void write_address(std::uint8_t* out, const Address& a) noexcept;      // kAddressBytes
[[nodiscard]] bool read_address(const std::uint8_t* in, Address& out) noexcept;

}  // namespace jage::net
