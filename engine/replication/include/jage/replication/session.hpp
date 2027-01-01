#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/net/web_link.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/net/host.hpp"
#include "jage/net/simulator.hpp"
#include "jage/replication/replication.hpp"

// Sessions (manual 27 "Sessions and worlds"): a networked world with its simulation, transport and replication; server, client and host
// worlds in one process or in separate ones; the process registry the bootstrap, the C# surface and the editor use.
namespace jage::replication {

// The clock the scripting surface's networked worlds run on: a test's stepped clock, else the host's frame clock when it steps
// at a fixed rate (jage play --fixed-hz), else the platform clock; a world with a peer in another process runs on the real one.
[[nodiscard]] std::int64_t network_clock_ns();

// A world's time over a source that may change (its own clock, its in-process server's, the real one): a change continues from
// the newest reading at the new source's rate, never back and without a jump; without a change it is the source's reading exactly.
struct WorldClock {
    std::int64_t now(std::int64_t source_ns) noexcept;
    void switch_source(std::int64_t source_ns) noexcept;
    std::int64_t offset = 0, last = 0;
    bool read = false;
};

// A server's listeners for pages beside its UDP port (manual 29, "Browser clients"); a port of 0 picks one.
struct WebListening {
    std::optional<std::uint16_t> websocket, webtransport;
    std::string websocket_bind = "127.0.0.1";    // the interface of the port without TLS: a proxy on another machine needs the one it reaches
    jage::net::WebListenerOptions options;       // max_clients comes from the session
};

struct SessionOptions {
    NetRole role = NetRole::Server;
    std::string name;
    std::uint32_t hz = 30;
    std::uint64_t protocol_id = net::kDefaultProtocolId;
    std::uint32_t max_clients = 64;
    std::uint32_t away_seconds = 0;              // server: how long an admitted client that is away keeps its place, 1 to 60; 0: 20, and 60 where a player hosts
    ReceiveRates receive;
    std::uint32_t bandwidth_kbps = 0;            // the per-connection send budget of the transport (server)
    // Server: the account service's token keys besides the process's local key, and the addresses its tokens name (empty: any).
    std::vector<net::TokenKey> token_keys;
    std::vector<net::Address> public_addresses;
    bool lan = false;                            // listen starts a LAN host with discovery and a join code; its tokens alone are admitted
    net::LanHostConfig lan_config;               // name, code and discovery port; the rest comes from this session and from listen
    int lan_ask_ms = net::kLanAskMs;             // client: how long join_lan asks a host that says nothing
    WebListening web;                            // what listen and listen_web open for pages
    ServerConfig server;
    ClientConfig client;
    std::function<std::int64_t()> clock;         // monotonic nanoseconds; null: the platform clock
    // `clock` paces the session while its peers live in this process; a peer in another process puts it on the real clock
    bool real_clock_beyond_process = false;
    bool (*clock_runs)() = nullptr;  // whether `clock` runs with the monotonic one now; null: only without a `clock`
    bool answer_while_standing = false;  // a player hosts here: the keep-alive thread answers his guests while a level loads (manual 25)
};

// Real nanoseconds times a time scale num / den, counted in integers from where the scale last changed: exact for every reading,
// saturating at the ends of int64, and never back while the real clock is not, since a new scale counts from the newest reading.
struct ScaledClock {
    std::int64_t now(std::int64_t real_ns, std::uint64_t num, std::uint64_t den) noexcept;  // a reading at the scale num / den
    [[nodiscard]] std::int64_t at(std::int64_t real_ns) const noexcept;                   // the time at the current scale, no reading
    std::int64_t real = -1, scaled = 0;               // the newest reading
    std::int64_t anchor_real = 0, anchor_scaled = 0;  // where the scale num / den began
    std::uint64_t num = 1, den = 1;
};

// How a client's join by code stands (Session::join_lan); Connecting and later follow the connection.
enum class LanJoinState : std::uint8_t {
    None = 0, Asking = 1, Connecting = 2, Joined = 3, WrongCode = 4, NoAnswer = 5, OtherVersion = 6, Full = 7,
    Waits = 8,    // the host answers and takes no code now
    Refused = 9,  // the game on the host did not admit the player
    Closed = 10   // the connection ended for the reason NetConnection names
};

// One networked world. A server listens on any number of links; a client connects with a connect token.
class Session;
namespace detail {
[[nodiscard]] std::uint64_t next_simulated_ordinal(Session& server) noexcept;
}  // namespace detail

class Session {
public:
    explicit Session(SessionOptions options);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] NetRole role() const noexcept { return options_.role; }
    [[nodiscard]] const std::string& name() const noexcept JAGE_LIFETIMEBOUND { return options_.name; }
    [[nodiscard]] std::uint64_t id() const noexcept { return id_; }
    [[nodiscard]] ecs::World& world() noexcept JAGE_LIFETIMEBOUND { return *world_; }
    [[nodiscard]] sim::Simulation& simulation() noexcept JAGE_LIFETIMEBOUND { return *sim_; }
    [[nodiscard]] ServerReplication* server() noexcept JAGE_LIFETIMEBOUND { return server_.get(); }
    [[nodiscard]] ClientReplication* client() noexcept JAGE_LIFETIMEBOUND { return client_.get(); }
    [[nodiscard]] net::Server* transport_server() noexcept { return transport_server_; }
    // With real_clock_beyond_process: the client's server or one of the server's clients lives in another process.
    [[nodiscard]] bool beyond_process() const noexcept { return beyond_; }
    // Server: one of its links receives what is sent to `a` (an in-process loopback address, or a UDP port of this machine).
    [[nodiscard]] bool listens_on(const net::Address& a) const;
    [[nodiscard]] net::Client* transport_client() noexcept JAGE_LIFETIMEBOUND { return transport_client_.get(); }
    [[nodiscard]] const SessionOptions& options() const noexcept JAGE_LIFETIMEBOUND { return options_; }
    [[nodiscard]] std::int64_t now() const;

    [[nodiscard]] bool configure_host(const SessionOptions& options);
    // Server links: UDP (dedicated, or the bootstrap's local host), a loopback hub in process (the editor's multiplayer play, tests), any
    // other link (WebSocket, WebTransport). Several may serve one world at once; a LAN session's UDP listener is its LAN host.
    bool listen_udp(const net::Address& bind, std::string& error);
    bool listen_loopback(net::LoopbackHub& hub, std::uint64_t address_id);
    void add_link(net::Link& link);
    // The listeners of SessionOptions::web beside the others, WebTransport on the interface of `bind`: pages and desktop clients share the world.
    bool listen_web(const net::Address& bind, std::string& error);
    // UDP on `bind`, or the LAN host, and those listeners: every port opens before any joins the server, and a refused one leaves none open.
    bool listen(const net::Address& bind, std::string& error);
    // What they listen on: the endpoint a client on this machine uses, a pin included when the certificate is self-signed.
    [[nodiscard]] const std::vector<std::string>& web_endpoints() const noexcept JAGE_LIFETIMEBOUND { return web_endpoints_; }
    bool listen_relay(std::uint64_t self);
    bool connect_relay(std::uint64_t self, std::uint64_t owner, std::span<const std::uint8_t> token);
    // The provider's functions for the relay link (RelayLink::set_exchange); the keep-alive thread starts or stops with them at once.
    bool set_relay_exchange(const net::RelayExchange& exchange);
    [[nodiscard]] bool keeps_alive() const noexcept { return keep_alive_ != nullptr; }  // the keep-alive thread speaks for this end while it stands
    bool grant_relay(std::uint64_t peer, std::span<std::uint8_t, net::kConnectTokenBytes> token);
    void revoke_relay(std::uint64_t peer);
    [[nodiscard]] net::RelayLink* relay() noexcept { return relay_; }
    [[nodiscard]] net::LanHost* lan() noexcept JAGE_LIFETIMEBOUND { return lan_.get(); }
    // The address the first link listens on (the LAN host's game port), with the port the system gave a bind to port 0.
    [[nodiscard]] net::Address listen_address() const;
    // Server: the in-process loopback address attached beside its UDP or LAN listener (invalid when none).
    [[nodiscard]] net::Address in_process_address() const noexcept;

    // Client: a token and the link to send on (UDP, a loopback link, a simulated link, a WebSocket or WebTransport link). After a read
    // loss it connects again in place (ClientReplication::begin_rejoin); refused, it changes nothing.
    bool connect(std::span<const std::uint8_t> token, std::unique_ptr<net::Link> link, const net::Address& server = {});
    // Client: wraps `inner` in a SimulatedLink driven by this session's clock (the stepped clock for an in-process peer).
    bool connect_simulated(std::span<const std::uint8_t> token, std::unique_ptr<net::Link> inner, const net::SimProfile& outgoing,
                           const net::SimProfile& incoming, std::uint64_t seed, const net::Address& server = {});
    bool set_simulated_profile(const net::SimProfile& outgoing, const net::SimProfile& incoming);
    [[nodiscard]] net::SimulatedLink* simulated_link() noexcept JAGE_LIFETIMEBOUND { return simulated_link_; }
    // A client connects while its transport is idle; a close no update read yet does not refuse (manual 29, "Joining again").
    [[nodiscard]] bool may_connect(std::string& why) const;
    // Reads a close the transport finished that no update read yet, as connect and switch_server do first; false: why names it.
    bool read_pending_close(std::string& why);
    // With `token` over the in-process loopback link for a registered server of this process, else over UDP from an ephemeral port; `path` puts it behind a network simulator on this session's clock.
    bool connect_udp(std::span<const std::uint8_t> token, std::string& error, const net::SimPath* path = nullptr);
    // A wss://, ws:// or https:// endpoint (jage::net::WebEndpoint): the token's own addresses are for UDP alone.
    bool connect_web(std::string_view endpoint, std::span<const std::uint8_t> token, std::string& error);
    void disconnect(NetDisconnectReason reason = NetDisconnectReason::Requested);  // the server learns the reason
    // Client: background jobs ask the LAN host answering searches at `host`, an update connects once let in; a disconnect, a further call or connect ends it at once.
    bool join_lan(const net::Address& host, std::uint32_t join_code, std::string& error);
    [[nodiscard]] LanJoinState lan_join() const noexcept { return lan_join_; }

    // Client: the connection switched in place to the server of `token` over the link connect_udp takes for it (ClientReplication::begin_switch). With `from`,
    // the old server's tick the travelling body is of (ZoneHandover::tick), the own body runs on; a simulator goes along, or `path` names one.
    bool switch_server(std::span<const std::uint8_t> token, std::string& error, NetTick from = {}, const net::SimPath* path = nullptr);
    // The same to a named endpoint, as ZoneHandover carries it: a wss://, ws:// or https:// one over a web session, any other over UDP to the token's own addresses.
    bool switch_server(std::string_view endpoint, std::span<const std::uint8_t> token, std::string& error, NetTick from = {});
    // The same over `inner` behind a network simulator, as connect_simulated.
    bool switch_simulated(std::span<const std::uint8_t> token, std::unique_ptr<net::Link> inner, const net::SimProfile& outgoing, const net::SimProfile& incoming,
                          std::uint64_t seed, const net::Address& server, std::string& error, NetTick from = {});
    // True when this registered client's `token` names a registered server listening in the same process.
    [[nodiscard]] bool targets_in_process_server(std::span<const std::uint8_t> token) const;
    [[nodiscard]] net::Link* link() noexcept JAGE_LIFETIMEBOUND { return link_.get(); }

    // Runs what the clock asks for: the server its fixed steps, a client the steps of its synchronised clock; the transport in between.
    void update(std::int64_t now_ns);
    void update() { update(now()); }
    // The events of every step the last update ran, each once (server and client); received() holds the running step's, which a system reads
    [[nodiscard]] std::span<const ReceivedEvent> received_this_update() const noexcept JAGE_LIFETIMEBOUND { return update_events_; }
    // True while update runs a step of this session's simulation
    [[nodiscard]] bool stepping() const noexcept { return stepping_; }
    // Every step's events since the previous call (the newest 4096 when nobody calls): what code outside the steps reads
    [[nodiscard]] std::span<const ReceivedEvent> received_since_read() noexcept JAGE_LIFETIMEBOUND;
    // the transport alone: receives and sends (heartbeats) without a step
    void update_transport(std::int64_t now_ns);
    [[nodiscard]] std::uint64_t steps() const noexcept;
    // State that lives as long as the session's world (a scene's queries and systems); released before the world.
    void attach(std::shared_ptr<void> state) { attached_.push_back(std::move(state)); }

private:
    friend std::uint64_t register_session(std::unique_ptr<Session>);
    friend std::uint64_t detail::next_simulated_ordinal(Session&) noexcept;
    SessionOptions options_;
    std::uint64_t id_ = 0;
    std::unique_ptr<ecs::World> world_;
    std::unique_ptr<sim::Simulation> sim_;
    std::unique_ptr<net::Server> owned_server_;
    net::Server* transport_server_ = nullptr;
    std::unique_ptr<net::LanHost> lan_;
    struct WebPorts {
        std::vector<std::unique_ptr<net::Link>> links;
        std::vector<std::string> endpoints;
        std::vector<std::uint16_t> ports;
    };
    [[nodiscard]] std::unique_ptr<net::Link> open_udp(const net::Address& bind, std::string& error) const;
    [[nodiscard]] bool listen_lan(const net::Address& bind, bool pages, std::string& error);
    void answer_while_standing();
    struct LanAsking;
    std::shared_ptr<LanAsking> asking_;  // shared with the job that asks
    LanJoinState lan_join_ = LanJoinState::None;
    void end_lan_join() noexcept;
    void ask_lan();
    void read_lan_answer();
    void follow_lan_join();
    [[nodiscard]] bool open_web(const net::Address& bind, WebPorts& out, std::string& error) const;
    void add_web(WebPorts&& ports);
    std::vector<std::unique_ptr<net::Link>> links_, web_links_;
    std::vector<std::string> web_endpoints_;
    std::vector<std::uint16_t> web_ports_;  // of web_endpoints_
    std::uint16_t web_peer_port_ = 0;       // client: the port of its web server when that is on this machine
    std::unique_ptr<net::Link> link_, idle_link_;
    std::unique_ptr<net::Client> transport_client_;
    std::unique_ptr<net::KeepAlive> keep_alive_;  // a client whose server runs on without it, a server that answers while it stands
    std::unique_ptr<ServerReplication> server_;
    std::unique_ptr<ClientReplication> client_;
    StepCount server_count_;
    std::int64_t presented_ = -1, presented_real_ = -1;  // the last update's scaled and real time
    std::vector<ReceivedEvent> update_events_;
    bool stepping_ = false;
    std::vector<ReceivedEvent> unread_;
    bool unread_taken_ = false;
    void note_step_events(std::span<const ReceivedEvent> step);
    [[nodiscard]] bool check_ticket(std::span<const std::uint8_t> token, net::ConnectToken& parsed, std::string& error);
    ScaledClock clock_;  // the session's clock: real time times its simulation's time scale
    mutable WorldClock world_clock_;
    bool beyond_ = false;
    std::uint64_t peer_server_ = 0, peer_signature_ = 0;  // client: its in-process server; server: its clients over IP
    net::Address peer_address_;
    [[nodiscard]] std::int64_t source_now() const;
    void follow(bool beyond, std::uint64_t server);
    void watch_transport();
    bool version_waits_ = false;  // client: joined while its game loads, so the version and the thread wait for the load's end
    void send_waiting_version();
    [[nodiscard]] const Session* server_here() const;
    [[nodiscard]] bool stands_with_server() const;
    void ensure_in_process_link();
    [[nodiscard]] std::unique_ptr<net::Link> open_token_link(const net::ConnectToken& parsed, net::Address& server_out, std::string& error) const;
    bool connect_link(std::span<const std::uint8_t> token, const net::ConnectToken& parsed, std::unique_ptr<net::Link> link,
                      const net::Address& server, net::SimulatedLink* sim = nullptr);
    [[nodiscard]] std::unique_ptr<net::Link> behind_simulator(std::unique_ptr<net::Link> inner, const net::SimPath& path, net::SimulatedLink*& sim);
    bool web_connect(bool sent, const jage::net::WebEndpoint& to, std::string& error);
    bool switch_link(std::span<const std::uint8_t> token, const net::ConnectToken& parsed, std::unique_ptr<net::Link> link, const net::Address& server, net::SimulatedLink* sim,
                     std::string& error, NetTick from);
    net::RelayLink* relay_ = nullptr;
    std::uint64_t in_process_id_ = 0;
    net::SimulatedLink* simulated_link_ = nullptr;
    mutable std::int64_t pinned_now_ = -1;
    std::uint64_t simulated_ordinal_ = 0;
    bool connected_once_ = false;
    void refresh_peer();
    [[nodiscard]] bool joined_here(const net::Address& client) const;
    [[nodiscard]] std::int64_t scaled_now(std::int64_t now_ns);
    std::vector<std::shared_ptr<void>> attached_;
};

// The process registry: ids from 1, a world's session, the update of every session (the host's frame end calls it).
std::uint64_t register_session(std::unique_ptr<Session> session);
[[nodiscard]] Session* find_session(std::uint64_t id) noexcept;
[[nodiscard]] Session* session_of(const ecs::World& w) noexcept;
bool destroy_session(std::uint64_t id);
[[nodiscard]] std::vector<Session*> sessions();
void update_sessions(std::int64_t now_ns);
void update_sessions();

// The process's local token issuer: one key per process (key id 255), tokens for local servers (loopback, the bootstrap's UDP host).
constexpr std::uint8_t kLocalKeyId = 255;
[[nodiscard]] const net::Key& local_token_key();
[[nodiscard]] std::array<std::uint8_t, net::kConnectTokenBytes> local_token(std::uint64_t client_id, std::span<const net::Address> servers,
                                                                            std::uint64_t protocol_id = net::kDefaultProtocolId);

struct LocalHostOptions {
    std::uint32_t clients = 2;
    std::uint32_t hz = 30;
    std::string profile = "none";                // the network simulator profile of every client (net::sim_profile)
    std::uint64_t seed = 1;
    bool thin = false;                           // thin clients: no prediction
    std::uint32_t bandwidth_kbps = 0;
    std::uint32_t max_clients = 0;               // the server's slots; 0: the clients and 8 more, at least 16
    ServerConfig server;
    ClientConfig client;
    std::function<std::int64_t()> clock;
    // builds the same start state into each world (prefabs, singletons): called for the server and every client with its role
    std::function<void(Session&)> setup;
};

// A server and N clients in one process over a loopback hub, each client behind its own network simulator: the editor's multiplayer
// play, the tests and the bench.
class LocalHost {
public:
    explicit LocalHost(LocalHostOptions options);
    ~LocalHost();
    LocalHost(const LocalHost&) = delete;
    LocalHost& operator=(const LocalHost&) = delete;
    [[nodiscard]] Session& server() noexcept JAGE_LIFETIMEBOUND { return *server_; }
    [[nodiscard]] Session& client(std::size_t i) noexcept JAGE_LIFETIMEBOUND { return *clients_[i]; }
    [[nodiscard]] std::size_t client_count() const noexcept { return clients_.size(); }
    Session& add_client() JAGE_LIFETIMEBOUND;
    // add_client in two halves, for a start whose worlds are filled over frames: the session with its setup, then its link to the server.
    Session& make_client() JAGE_LIFETIMEBOUND;
    Session& join_client() JAGE_LIFETIMEBOUND;  // the client made last
    void remove_client(std::size_t i);
    // The simulator of client i in both directions; false for an unknown profile or client.
    bool set_profile(std::size_t i, std::string_view profile);
    bool set_profile(std::size_t i, const net::SimProfile& up, const net::SimProfile& down);
    [[nodiscard]] net::SimulatedLink* link(std::size_t i) noexcept;
    void update(std::int64_t now_ns);
    // The server alone, each client's simulator flushed before and after it: a network carries datagrams between the client's frames.
    void update_server(std::int64_t now_ns);
    [[nodiscard]] net::LoopbackHub& hub() noexcept JAGE_LIFETIMEBOUND { return hub_; }
    [[nodiscard]] const LocalHostOptions& options() const noexcept JAGE_LIFETIMEBOUND { return options_; }
private:
    LocalHostOptions options_;
    net::LoopbackHub hub_{1u << 16};
    std::unique_ptr<Session> server_;
    std::vector<std::unique_ptr<Session>> clients_;
    std::unique_ptr<Session> made_;           // by make_client, until join_client
    std::vector<net::SimulatedLink*> links_;  // each client's simulator; its session owns it
    std::uint64_t next_client_ = 1;
};

}  // namespace jage::replication
