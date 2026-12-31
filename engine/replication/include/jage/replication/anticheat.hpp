#pragma once
#include "jage/replication/authority.hpp"
#include "jage/net/token.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::replication {
enum class Integrity : std::uint8_t { Unknown, Protected, Unprotected, Violated };
enum class PeerAction : std::uint8_t { None, Kick, BanTemporary, BanPermanent };
inline constexpr std::size_t kMaxProviderMessage = 1024;
struct ProviderInfo { std::string_view name, version; bool client = false, server = false; };
struct PeerIdentity { std::uint32_t connection; std::uint64_t account, character; std::string_view subject; std::string_view address; bool unprotected_platform; };
struct AntiCheatHost {                          // the engine's side, valid from begin to end
    void* self;
    bool (*send)(void* self, std::uint32_t connection, std::span<const std::byte> message);   // 0: the server
    void (*local_state)(void* self, Integrity state, std::uint32_t reason, std::string_view text);
    void (*peer_state)(void* self, std::uint32_t connection, Integrity state);
    void (*peer_action)(void* self, std::uint32_t connection, PeerAction action, std::uint32_t reason, std::string_view text);
};
class AntiCheatProvider {
public:
    virtual ~AntiCheatProvider() = default;
    [[nodiscard]] virtual ProviderInfo info() const = 0;
    [[nodiscard]] virtual bool begin_client(const AntiCheatHost& host, std::string_view subject, std::string& error) = 0;
    virtual void end_client() = 0;
    [[nodiscard]] virtual bool begin_server(const AntiCheatHost& host, std::string_view server_name, std::string& error) = 0;
    virtual void end_server() = 0;
    virtual void register_peer(const PeerIdentity& peer) = 0;
    virtual void unregister_peer(std::uint32_t connection) = 0;
    virtual void receive(std::uint32_t connection, std::span<const std::byte> message) = 0;
    virtual void receive_from(const AntiCheatHost&, std::uint32_t id, std::span<const std::byte> bytes) { receive(id, bytes); }
    virtual void end_host(const AntiCheatHost&, bool server) { if (server) end_server(); else end_client(); }
    virtual void tick(std::uint32_t net_tick) = 0;                       // main thread, once per update
    virtual void forward(const Violation& v) = 0;                        // records at or above the policy's forward response
    virtual void sanction(const PeerIdentity& peer, PeerAction action, std::uint32_t seconds, std::string_view reason) = 0;
};
[[nodiscard]] bool register_provider(AntiCheatProvider& provider);
void unregister_provider(AntiCheatProvider& provider);
struct AuthorityNotice {
    std::uint32_t code = 0;
    std::uint64_t until = 0, check = 0;
    std::uint8_t text[256]{};
};
struct AntiCheatClientMessage {
    std::uint64_t provider = 0;
    std::uint32_t length = 0;
    std::uint8_t bytes[kMaxProviderMessage]{};
};
struct AntiCheatServerMessage {
    std::uint64_t provider = 0;
    std::uint32_t length = 0;
    std::uint8_t bytes[kMaxProviderMessage]{};
};
class ClientReplication;
class Protection {
public:
    explicit Protection(ServerReplication* server, ClientReplication* client);
    ~Protection();
    bool configure(std::string_view policy, std::string& error);
    void start();
    void stop();
    void join(ecs::Entity c, std::uint32_t id, const net::TokenClaims& claims);
    void leave(std::uint32_t id);
    bool ready(std::uint32_t id) const;
    void receive(std::uint32_t id, std::uint64_t provider, const std::uint8_t* bytes, std::uint32_t size);
    void tick(std::uint32_t tick);
    void set_ban_until(std::uint64_t until);
    void forward(std::span<const Violation> stream);
    std::string snapshot() const;
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};
}
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::AuthorityNotice, "AuthorityNotice");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::AntiCheatClientMessage, "AntiCheatClientMessage");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::AntiCheatServerMessage, "AntiCheatServerMessage");
JAGE_FP_STRICT_END
