#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/net/crypto.hpp"
#include "jage/net/link.hpp"
#include "jage/net/token.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::replication { class Session; }

// The transport (manual 25): connections from connect tokens, encrypted packets, three channel kinds.
namespace jage::net {

enum class ChannelKind : std::uint8_t {
    ReliableOrdered,      // events and RPCs: every message, in send order
    ReliableUnordered,    // bulk: every message, as it completes
    UnreliableSequenced,  // snapshots: newest wins, older ones that arrive late are dropped
};
[[nodiscard]] std::string_view channel_kind_name(ChannelKind k) noexcept;

struct ChannelConfig {
    ChannelKind kind = ChannelKind::ReliableOrdered;
    std::uint32_t max_message_bytes = 256 * 1024;       // larger messages are refused; above a datagram they fragment
    std::uint32_t max_receive_bytes = 0;                // the peer's messages above this are a protocol violation; 0: max_message_bytes
    std::uint32_t window_messages = 1024;               // reliable: messages in flight; also the receive window
    std::uint32_t buffer_bytes = 1024 * 1024;           // queued send bytes and reliable reassembly; unreliable evicts oldest when full
    std::uint32_t receive_messages_per_second = 0;      // a rate limit per connection (inputs, RPCs); 0: none. Over it: unreliable dropped, reliable closes
    std::uint32_t receive_burst = 0;                    // the limit's burst; 0: one second's worth
    std::int64_t unreliable_timeout_ns = 200'000'000;   // unreliable: a queued message older than this is dropped
};

constexpr std::size_t kMaxChannels = 16;
constexpr std::size_t kFragmentBytes = 1024;

struct Config {
    std::uint64_t protocol_id = kDefaultProtocolId;      // the game and its build; both ends must agree
    std::vector<ChannelConfig> channels = default_channels();
    std::uint32_t bandwidth_kbps = 0;                    // the per-connection send budget; 0: congestion control alone
    std::uint32_t min_send_kbps = 256;                   // the congestion window never shrinks below this rate times the RTT
    std::int64_t keepalive_ns = 100'000'000;             // a packet at least this often, so acks and RTT keep flowing
    std::int64_t max_ack_delay_ns = 10'000'000;
    std::uint32_t max_pending_receive_bytes = 16u << 20; // delivered but not yet polled; a peer that outruns it is disconnected. Also what clients that left may leave a server that stands
    bool any_thread = false;                             // a server whose keep_alive and set_away other threads call: its calls take a lock
    [[nodiscard]] static std::vector<ChannelConfig> default_channels();  // 0 reliable ordered, 1 unreliable sequenced, 2 reliable unordered
};

enum class DisconnectReason : std::uint8_t {
    None,
    Requested,        // the peer or the application closed it
    Timeout,          // no packet for the token's timeout
    Denied,           // the server is full or refused the client id
    TokenExpired,     // the token expired before the handshake finished
    ConnectFailed,    // no server in the token answered
    ProtocolError,    // the peer broke the protocol
    ServerShutdown,
    VersionMismatch,  // the peer runs another replication protocol version (manual 27)
    NotApproved,      // the game refused the connection's admission
    AuthenticationFailed,  // the game refused the connection's credentials
    ClosedByPeer,     // replication's name for a Requested close the other end asked for; never on the wire
};
// The last reason a disconnect frame may carry.
inline constexpr DisconnectReason kLastWireReason = DisconnectReason::AuthenticationFailed;
[[nodiscard]] std::string_view disconnect_reason_name(DisconnectReason r) noexcept;

enum class SendResult : std::uint8_t { Queued, NotConnected, BadChannel, TooLarge, QueueFull };

struct ConnectionStats {
    double rtt_ms = 0, rtt_var_ms = 0, min_rtt_ms = 0;
    std::uint64_t cwnd_bytes = 0, bytes_in_flight = 0, ssthresh_bytes = 0;
    std::uint64_t packets_sent = 0, packets_received = 0, packets_acked = 0, packets_lost = 0;
    std::uint64_t bytes_sent = 0, bytes_received = 0;
    std::uint64_t messages_sent = 0, messages_delivered = 0, messages_resent = 0;
    std::uint64_t messages_dropped = 0;          // unreliable messages that timed out in the queue, or that newer ones replaced while the owner stood
    std::uint64_t messages_rate_limited = 0;     // received messages over the channel's rate limit
    std::uint64_t fragments_sent = 0, fragments_received = 0;
    std::uint64_t protocol_violations = 0;       // authenticated frames that broke a limit
    std::uint64_t congestion_events = 0, congestion_undos = 0, spurious_losses = 0, persistent_congestions = 0, pto_count = 0, migrations = 0;
    std::uint64_t receive_buffered_bytes = 0;    // reassembly and undelivered messages, bounded by the channel configs
    RelayQuality relay;
    double loss = 0;                             // lost / (acked + lost) over the connection
    double send_kbps = 0, receive_kbps = 0;      // over the last second
};

struct ServerStats {
    std::uint64_t packets_received = 0, packets_dropped = 0;
    std::uint64_t passed_over = 0;  // of the dropped ones those that carried nothing and never reached the transport (Link::passed_over)
    std::uint64_t dropped_malformed = 0, dropped_token = 0, dropped_expired = 0, dropped_replay = 0, dropped_decrypt = 0, dropped_rate = 0, dropped_unknown = 0;
    std::uint64_t connects = 0, denied = 0, timeouts = 0, migrations = 0, stats_queries = 0, repeated_responses = 0;
    std::uint64_t pending_handshakes = 0, token_history = 0;  // table sizes after the last update, bounded by the config
};

using ClientIndex = std::uint32_t;

struct Event {
    enum class Kind : std::uint8_t { None, Connected, Disconnected, Message };
    Kind kind = Kind::None;
    ClientIndex client = 0;                 // the server's slot; 0 on a client
    std::uint8_t channel = 0;
    std::span<const std::uint8_t> data;     // a Message's bytes; Connected: the token's user data. Valid until the next poll or update
    DisconnectReason reason = DisconnectReason::None;
    std::uint16_t game_code = 0;
    std::uint64_t client_id = 0;
    bool by_peer = false;                   // Disconnected: the other end said it; false: this end decided
};

class Session;  // one connection's reliability, channels and congestion state (src/session.hpp)

struct TokenKey {
    std::uint8_t id = 0;
    Key key{};
};

struct ServerConfig {
    Config transport;
    std::vector<TokenKey> token_keys;                       // key id and key; several during a rotation
    std::vector<Address> public_addresses;                  // the identities a token must name; empty: the links' own addresses
    bool check_server_address = true;                       // false for a host whose token key is its own (LAN, loopback)
    std::uint32_t max_clients = 64;                         // a player who comes back gets in above it; the owner has to end their older connection (manual 25, "Connect tokens")
    std::uint32_t away_seconds = kServerAwaySeconds;        // how long an admitted client that says it is away keeps its place, at most kAwaySeconds
    std::uint32_t connects_per_second = 4;                  // per source address, burst 8
    std::uint32_t max_pending = 1024;                       // handshakes in progress
    std::uint64_t (*unix_seconds)() = nullptr;              // the clock tokens expire on; null: the wall clock
};

class Server {
public:
    explicit Server(ServerConfig config);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    [[nodiscard]] bool configure_before_listen(ServerConfig config);
    void reserve_snapshot(ClientIndex client, std::uint8_t channel, std::uint32_t bytes, std::uint32_t hz);
    // Clients arrive over any added link: UDP, loopback, WebSocket, WebTransport. The link outlives the server.
    void add_link(Link& link);
    void forget_pending(Link& link, const Address& address);
    // Receives every waiting datagram, runs timers and sends what is due. `now_ns` is a monotonic clock.
    void update(std::int64_t now_ns);
    // As Client::keep_alive, for every connection on an any_thread() link; the clients read that this server stands. On another link the
    // peer stands with it (a player of this process), so its time stands too.
    void keep_alive(std::int64_t now_ns);
    void keep_alive();
    void set_away(bool away);                            // as Client::set_away: the clients wait kAwaySeconds
    [[nodiscard]] bool any_thread_link() const noexcept;  // one of its links serves keep_alive
    [[nodiscard]] bool poll(Event& out);
    [[nodiscard]] bool events_pending() const noexcept;  // connection events the next poll hands out before any message
    SendResult send(ClientIndex client, std::uint8_t channel, std::span<const std::uint8_t> message);
    void disconnect(ClientIndex client, std::uint16_t game_code = 0);
    void disconnect(ClientIndex client, DisconnectReason reason, std::uint16_t game_code = 0);  // the peer learns the reason and the game code
    void shutdown();  // disconnects every client cleanly
    void admit(ClientIndex client);  // the application let it in: from here on its word that it is away keeps its place
    [[nodiscard]] bool connected(ClientIndex client) const noexcept;
    [[nodiscard]] std::uint32_t client_count() const noexcept;
    [[nodiscard]] std::uint32_t max_clients() const noexcept;
    [[nodiscard]] std::uint32_t login_limit() const noexcept;
    [[nodiscard]] Nonce connect_nonce(ClientIndex client) const noexcept;
    [[nodiscard]] bool reserve_handover(std::uint64_t account, std::uint64_t character, bool game);
    bool release_handover(std::uint64_t account, std::uint64_t character);  // the reserved place is free at once; false when none was kept for them
    [[nodiscard]] bool handover_room(bool game) const noexcept;  // whether one more arrival has a place
    [[nodiscard]] std::uint64_t client_id(ClientIndex client) const noexcept;
    [[nodiscard]] Address client_address(ClientIndex client) const noexcept;
    [[nodiscard]] Address client_remote(ClientIndex client) const;  // the machine the client plays on (Link::remote)
    // How long the client's owner has stood or been away as its packets say; -1 while it runs, and for no client. A silent one says nothing.
    [[nodiscard]] std::int64_t client_stood_ns(ClientIndex client) const noexcept;
    // The silence after which the client's connection ends, as its token says (TokenRequest::timeout_seconds), in ns; 0 for no client.
    [[nodiscard]] std::int64_t client_timeout_ns(ClientIndex client) const noexcept;
    // The longest time since the last call without any packet of the client, keepalives among them, or in which this server's owner stood, in ns
    // of update's clock; it starts over.
    [[nodiscard]] std::int64_t take_silence(ClientIndex client) noexcept;
    [[nodiscard]] ConnectionStats connection_stats(ClientIndex client) const;
    [[nodiscard]] std::size_t send_budget(ClientIndex client) const noexcept;  // bytes the congestion window and budget allow now
    [[nodiscard]] const ServerStats& stats() const noexcept JAGE_LIFETIMEBOUND;
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

// `jage net session` (manual 27) belongs to replication, which installs it at static initialisation.
using SessionCommand = int (*)(std::span<const std::string_view> args);
void set_session_command(SessionCommand fn) noexcept;

// The operator's stats query (`jage net stats`): signed with a token key, answered as one JSON datagram.
[[nodiscard]] bool query_server_stats(const Address& server, const Key& key, std::uint8_t key_id, std::string& json, int timeout_ms = 2000);

enum class ClientState : std::uint8_t { Disconnected, SendingRequest, SendingResponse, Connected, Disconnecting };
[[nodiscard]] std::string_view client_state_name(ClientState s) noexcept;

// The handshake of the latest connect as this machine saw it (manual 25, "Why a connect failed").
struct ConnectAttempt {
    // None: nothing sent yet; LocalSend: no datagram left this machine, or the link ended before the first; Unreachable: the OS or the link reports the server gone; Silent: they left
    enum class Cause : std::uint8_t { None, LocalSend, Unreachable, Silent };
    std::uint64_t sent = 0;         // handshake datagrams the link took
    std::uint64_t failed = 0;       // handshake datagrams the link could not hand over
    Address sent_to, failed_to;     // where the latest of each was going
    platform::SendFailure failure;  // why the latest failed one did, as the link names it
    [[nodiscard]] Cause cause() const noexcept;
};
[[nodiscard]] std::string_view connect_cause_name(ConnectAttempt::Cause c) noexcept;
[[nodiscard]] std::string connect_attempt_text(const ConnectAttempt& a);  // the cause in one sentence for a log line; empty for None

class Client {
public:
    explicit Client(Link& link, Config config = {});
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    // Starts the handshake with the servers the token names, or with `server` when given (a WebSocket or WebTransport session).
    [[nodiscard]] bool connect(std::span<const std::uint8_t> connect_token, std::int64_t now_ns, const Address& server = {});
    void update(std::int64_t now_ns);
    // Advances the handshake and connection while the owner stands, for kStandSeconds from connect or the latest owner update.
    void keep_alive(std::int64_t now_ns);
    void keep_alive();  // the same by the monotonic clock, once the owner stood for 250 ms (KeepAlive)
    // The process may stop with all its threads (a phone app in the background), or runs again: a server that admitted it waits ServerConfig::away_seconds.
    void set_away(bool away);
    // How long the server's owner has stood as its packets say (a player who hosts loads a level, or his phone stopped the app); -1 while it runs.
    [[nodiscard]] std::int64_t server_stood_ns() const noexcept;
    [[nodiscard]] bool poll(Event& out);
    SendResult send(std::uint8_t channel, std::span<const std::uint8_t> message);
    // Leaves once the reliable data went out; the server learns the reason (one up to kLastWireReason, else Requested).
    void disconnect(DisconnectReason reason = DisconnectReason::Requested);
    // Tells the server at once, without the grace for unsent reliable data (a client leaving for another server).
    void close_now();
    [[nodiscard]] ClientState state() const noexcept;
    [[nodiscard]] DisconnectReason last_reason() const noexcept;
    [[nodiscard]] ClientIndex client_index() const noexcept;
    [[nodiscard]] Address server_address() const noexcept;
    [[nodiscard]] ConnectionStats connection_stats() const;
    [[nodiscard]] std::size_t send_budget() const noexcept;
    [[nodiscard]] const ConnectAttempt& connect_attempt() const noexcept JAGE_LIFETIMEBOUND;  // owner snapshot until its next query
    void rebind(Link& link);  // the client's network changed: continue on another link, the server migrates the connection
    struct Impl;
private:
    friend class jage::replication::Session;
    bool connect_with(std::span<const std::uint8_t> token, std::int64_t now_ns, const Address& server, std::uint8_t channel, std::span<const std::uint8_t> first);
    bool queue_first(std::uint8_t channel, std::span<const std::uint8_t> first);  // the same message later in the attempt
    std::unique_ptr<Impl> impl_;
};

// While it lives, the process's one keep-alive thread (a browser has none) calls `keep_alive()` of the end every 100 ms. The end outlives it,
// its owner updates it by a clock that runs with the monotonic one, a client's link is any_thread(), a server's Config::any_thread is set.
class KeepAlive {
public:
    explicit KeepAlive(Client& client);
    explicit KeepAlive(Server& server);
    ~KeepAlive();
    KeepAlive(const KeepAlive&) = delete;
    KeepAlive& operator=(const KeepAlive&) = delete;
private:
    void start(void (*keep)(void*));
    void* end_;
};

}  // namespace jage::net

JAGE_FP_STRICT_END
