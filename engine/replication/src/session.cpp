// Sessions: networked worlds with their transport, the process registry, the local token issuer and the in-process local host.
#include "jage/core/version.hpp"
#include "jage/replication/session.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <map>
#include <mutex>
#include <utility>

#include "internal.hpp"
#include "jage/replication/character.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/crypto.hpp"
#include "jage/net/token.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/web.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/unit_load.hpp"

namespace jage::replication {

net::Config transport_config(std::uint64_t protocol_id, bool server, const ReceiveRates& rates) {
    net::Config c;
    c.protocol_id = protocol_id;
    c.channels.assign(kChannelVoice + 1, net::ChannelConfig{});
    c.channels[kChannelReliable].kind = net::ChannelKind::ReliableOrdered;
    c.channels[kChannelSnapshot].kind = net::ChannelKind::UnreliableSequenced;
    c.channels[kChannelSnapshot].max_message_bytes = 64 * 1024;
    c.channels[kChannelBulk].kind = net::ChannelKind::ReliableUnordered;
    c.channels[kChannelUnreliable].kind = net::ChannelKind::UnreliableSequenced;
    auto& voice = c.channels[kChannelVoice];
    voice.kind = net::ChannelKind::UnreliableSequenced;
    voice.max_message_bytes = kVoiceBytes + 8;
    voice.window_messages = 32;
    voice.buffer_bytes = 8192;
    if (server) {
        voice.max_receive_bytes = kVoiceBytes + 4;
        voice.receive_messages_per_second = 60;
        voice.receive_burst = 10;
        // what one client may send: commands at a few per tick, events and RPCs within the per-tick bound of replication
        c.channels[kChannelSnapshot].receive_messages_per_second = rates.command_rate;
        c.channels[kChannelUnreliable].receive_messages_per_second = rates.unreliable_rate;
        c.channels[kChannelReliable].receive_messages_per_second = rates.reliable_rate;
        c.channels[kChannelReliable].receive_burst = rates.reliable_burst;
        // a client sends commands and RPCs, never large: its messages are bounded far below what the server sends
        c.channels[kChannelSnapshot].max_receive_bytes = kMaxCommandBytes;
        c.channels[kChannelReliable].max_receive_bytes = 8 * 1024;
        c.channels[kChannelBulk].max_receive_bytes = 8 * 1024;
        c.channels[kChannelUnreliable].max_receive_bytes = 4 * 1024;
    }
    return c;
}

namespace {

std::uint32_t away_seconds(const SessionOptions& o) noexcept {
    return o.away_seconds != 0 ? o.away_seconds : o.answer_while_standing ? net::kAwaySeconds : net::kServerAwaySeconds;
}

net::ServerConfig server_config(const SessionOptions& options, net::Config transport) {
    net::ServerConfig sc;
    sc.transport = std::move(transport);
    sc.token_keys = options.token_keys;
    sc.token_keys.push_back({kLocalKeyId, local_token_key()});
    sc.public_addresses = options.public_addresses;
    sc.check_server_address = !options.public_addresses.empty();
    sc.max_clients = options.max_clients;
    sc.away_seconds = away_seconds(options);
    return sc;
}

// A link with nothing behind it: a client session's transport before it connects.
class IdleLink final : public net::Link {
public:
    bool send(const net::Address&, std::span<const std::uint8_t>) override { return false; }
    std::ptrdiff_t receive(net::Address&, std::span<std::uint8_t>) override { return 0; }
    [[nodiscard]] net::Address local_address() const override { return {}; }
};

bool network_types_stated(std::string& error) {
    error = unstated_network_type(core::modules());
    return error.empty();
}
bool network_types_stated() {
    std::string error;
    if (network_types_stated(error)) return true;
    core::emit(core::Severity::Error, "replication", error);
    return false;
}

std::uint64_t unix_now() { return static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000); }

}  // namespace

Session::Session(SessionOptions options) : options_(std::move(options)) {
    if (options_.hz == 0) options_.hz = 30;
    world_ = std::make_unique<ecs::World>();
    sim_ = std::make_unique<sim::Simulation>(*world_, options_.hz);
    sim_->set_pace(sim::Pace::Unbounded);
    std::function<std::int64_t()> clock = options_.clock;
    if (options_.real_clock_beyond_process) clock = [this] { return now(); };
    if (options_.role == NetRole::Server) {
        net::Config transport = transport_config(options_.protocol_id, true, options_.receive);
        transport.bandwidth_kbps = options_.bandwidth_kbps;
        transport.any_thread = options_.answer_while_standing;
        owned_server_ = std::make_unique<net::Server>(server_config(options_, std::move(transport)));
        transport_server_ = owned_server_.get();
        if (!options_.name.empty()) options_.server.server_name = options_.name;
        server_ = std::make_unique<ServerReplication>(*world_, *sim_, *transport_server_, options_.server, clock);
        if (options_.answer_while_standing) answer_while_standing();
    } else {
        idle_link_ = std::make_unique<IdleLink>();
        transport_client_ = std::make_unique<net::Client>(*idle_link_, transport_config(options_.protocol_id, false));
        ClientConfig cc = options_.client;
        if (options_.role == NetRole::ThinClient) cc.predict = false;
        // the client's time (its tick, its prediction, its interpolation) is the session's scaled clock; its transport the real one
        client_ = std::make_unique<ClientReplication>(*world_, *sim_, *transport_client_, cc, [this] { return scaled_now(now()); });
        client_->set_transport_clock([this] { return now(); });
        // before the system stops the process the server hears that this client is away
        platform::set_suspend_listener(this, [](bool suspended, void* user) { static_cast<net::Client*>(user)->set_away(suspended); }, transport_client_.get());
    }
    install_character_motor(*this);
}

void Session::answer_while_standing() {
    options_.answer_while_standing = true;
    platform::set_suspend_listener(this, [](bool suspended, void* user) { static_cast<net::Server*>(user)->set_away(suspended); }, transport_server_);
}

namespace detail {
namespace {
std::atomic<std::size_t>& simulated_link_counter() noexcept {
    static std::atomic<std::size_t> count{0};
    return count;
}
}  // namespace
std::size_t active_simulated_links() noexcept { return simulated_link_counter().load(std::memory_order_relaxed); }
void note_simulated_link_delta(std::ptrdiff_t delta) noexcept {
    if (delta > 0) simulated_link_counter().fetch_add(static_cast<std::size_t>(delta), std::memory_order_relaxed);
    else if (delta < 0) simulated_link_counter().fetch_sub(static_cast<std::size_t>(-delta), std::memory_order_relaxed);
}
std::uint64_t next_simulated_ordinal(Session& server) noexcept { return server.simulated_ordinal_++; }

net::LoopbackHub& process_loopback_hub() {
    static auto* h = new net::LoopbackHub(1u << 16);
    return *h;
}

std::uint64_t next_client_loopback_id() noexcept {
    constexpr std::uint64_t kClientLoopbackBase = 4'000'000;
    static std::atomic<std::uint64_t> next{kClientLoopbackBase};
    return next.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace detail

namespace {
std::uint64_t next_session_loopback_id() noexcept {
    constexpr std::uint64_t kSessionLoopbackBase = 5'000'000;
    static std::atomic<std::uint64_t> next{kSessionLoopbackBase};
    return next.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

Session::~Session() {
    end_lan_join();
    keep_alive_.reset();
    if (lan_ != nullptr) lan_->stop_answering();
    if (version_waits_) scripting::forget_after_unit_load(this);
    platform::set_suspend_listener(this, nullptr, nullptr);
    if (simulated_link_ != nullptr) {
        if (transport_client_ != nullptr && transport_client_->state() != net::ClientState::Disconnected) transport_client_->close_now();
        simulated_link_->drain_outgoing();
    } else if (transport_client_ != nullptr && transport_client_->state() == net::ClientState::Connected) {
        transport_client_->disconnect();
    }
    if (transport_server_ != nullptr) transport_server_->shutdown();
    attached_.clear();
    client_.reset();
    server_.reset();
    sim_.reset();
    world_.reset();
}

namespace {
bool any_address(const net::Address& a) noexcept {
    for (const std::uint8_t b : a.bytes)
        if (b != 0) return false;
    return true;
}
// a link's own address whose peer never lives in this process
bool other_process(const net::Address& a) noexcept { return net::RelayLink::is_address(a) || jage::net::is_web_address(a); }
const char* no_udp_socket() noexcept {
    return platform::web::host_info().host == platform::web::Host::Native ? "cannot open a UDP socket" : "a page has no UDP: join over a wss:// or https:// endpoint of the server";
}
// loopback, the any address, or an address a socket of this machine can bind
bool this_machine(const net::Address& a) {
    if (a.kind == net::Address::Kind::IPv4 && (a.bytes[0] == 127 || any_address(a))) return true;
    if (a.kind == net::Address::Kind::IPv6) {
        bool low = a.bytes[15] <= 1;
        for (std::size_t i = 0; i < 15; ++i) low = low && a.bytes[i] == 0;
        if (low) return true;
    }
    net::UdpLink probe;
    net::Address bind = a;
    bind.port = 0;
    return probe.open(bind, 4096);
}
// the server session of this process that receives what is sent to `a`, 0 when it lives in another process
std::uint64_t in_process_server(const net::Address& a) {
    if (!a.valid()) return 0;
    for (Session* s : sessions())
        if (s->server() != nullptr && s->listens_on(a)) return s->id();
    return 0;
}
}  // namespace

std::int64_t WorldClock::now(std::int64_t source_ns) noexcept {
    constexpr std::int64_t hi = std::numeric_limits<std::int64_t>::max(), lo = std::numeric_limits<std::int64_t>::min();
    std::int64_t t = offset > 0 && source_ns > hi - offset ? hi : offset < 0 && source_ns < lo - offset ? lo : source_ns + offset;
    if (read && t < last) t = last;
    read = true;
    return last = t;
}

void WorldClock::switch_source(std::int64_t source_ns) noexcept { offset = read ? last - source_ns : 0; }

std::int64_t Session::source_now() const {
    if (beyond_) return platform::monotonic_ns();
    if (peer_server_ != 0)
        if (const Session* s = find_session(peer_server_); s != nullptr && s != this) return s->now();
    return detail::now_or(options_.clock);
}

std::int64_t Session::now() const {
    if (pinned_now_ >= 0) return pinned_now_;
    return options_.real_clock_beyond_process ? world_clock_.now(source_now()) : detail::now_or(options_.clock);
}

void Session::follow(bool beyond, std::uint64_t server) {
    if (beyond == beyond_ && server == peer_server_) return;
    if (world_clock_.read) (void)now();
    beyond_ = beyond;
    peer_server_ = server;
    if (world_clock_.read) world_clock_.switch_source(source_now());
    if (keep_alive_ != nullptr) watch_transport();
    static std::atomic<bool> told{false};
    if (beyond && options_.clock && scripting::host_clock() >= 0 && !told.exchange(true))
        core::emit(core::Severity::Info, "replication",
                   "the network time of " + options_.name + " follows the real clock: its peer is another process, and --fixed-hz paces only the sessions inside this one");
}

// The keep-alive thread speaks for this end while its main thread stands: for a player's host, and for a client unless its server stands
// with it. A stepped clock is not the thread's.
void Session::watch_transport() {
    bool speaks = options_.clock_runs != nullptr ? options_.clock_runs() : !options_.clock;
    if (options_.real_clock_beyond_process) speaks = speaks || beyond_;
    if (transport_server_ != nullptr) speaks = speaks && options_.answer_while_standing && transport_server_->any_thread_link();
    else speaks = speaks && link_ != nullptr && link_->any_thread() && !stands_with_server() && transport_client_->state() != net::ClientState::Disconnected &&
                  (!version_waits_ || client_->version_sent());
    if (!speaks) keep_alive_.reset();
    else if (keep_alive_ == nullptr) keep_alive_ = transport_server_ != nullptr ? std::make_unique<net::KeepAlive>(*transport_server_) : std::make_unique<net::KeepAlive>(*transport_client_);
}

// the client's server when it lives in this process, over a web port too
const Session* Session::server_here() const {
    if (peer_server_ != 0) return find_session(peer_server_);
    if (web_peer_port_ == 0) return nullptr;
    for (const Session* s : sessions())
        if (std::ranges::find(s->web_ports_, web_peer_port_) != s->web_ports_.end()) return s;
    return nullptr;
}

bool Session::stands_with_server() const {
    const Session* s = server_here();
    return s != nullptr && s->keep_alive_ == nullptr;
}

bool Session::listens_on(const net::Address& a) const {
    if (transport_server_ == nullptr || !a.valid() || jage::net::is_web_address(a)) return false;
    const auto at = [&](const net::Address& l) {
        if (a.kind == net::Address::Kind::Local || l.kind == net::Address::Kind::Local) return l == a;
        return l.kind == a.kind && l.port == a.port && (any_address(l) || l.bytes == a.bytes) && this_machine(a);
    };
    if (lan_ != nullptr && at(lan_->game_address())) return true;
    for (const auto& link : links_)
        if (at(link->local_address())) return true;
    return false;
}

bool Session::joined_here(const net::Address& client) const {
    if (id_ == 0) return false;
    for (Session* s : sessions())
        if (s != this && s->transport_client_ != nullptr && !s->beyond_ && s->peer_server_ == id_ && s->link_ != nullptr && s->link_->local_address().port == client.port) return true;
    return false;
}

// the clock follows the current peers: a server's clients over IP, a client's server once connected
void Session::refresh_peer() {
    if (transport_server_ != nullptr) {
        std::uint64_t signature = 0;
        const std::uint32_t n = transport_server_->max_clients();
        for (net::ClientIndex i = 0; i < n; ++i) {
            if (!transport_server_->connected(i)) continue;
            const net::Address a = transport_server_->client_address(i);
            if (a.kind != net::Address::Kind::Local || other_process(a)) signature = (signature ^ (a.hash() + i + 1)) * 1099511628211ull;
        }
        if (signature == peer_signature_) return;
        peer_signature_ = signature;
        bool beyond = false;
        for (net::ClientIndex i = 0; i < n && !beyond; ++i) {
            if (!transport_server_->connected(i)) continue;
            const net::Address a = transport_server_->client_address(i);
            beyond = other_process(a) || (a.kind != net::Address::Kind::Local && !joined_here(a));
        }
        follow(beyond, 0);
        return;
    }
    if (transport_client_ == nullptr || transport_client_->state() != net::ClientState::Connected) return;
    const net::Address a = transport_client_->server_address();
    if (a == peer_address_) return;
    peer_address_ = a;
    const std::uint64_t server = in_process_server(a);
    follow(server == 0, server);
}

bool Session::configure_host(const SessionOptions& options) {
    if (!owned_server_ || lan_ != nullptr || !sim_->can_modify_schedule()) return false;
    // a LAN host is a player's machine: it answers its guests while its main thread loads
    if (options.lan && !options_.answer_while_standing) answer_while_standing();
    auto transport = transport_config(options_.protocol_id, true, options.receive);
    transport.bandwidth_kbps = options.bandwidth_kbps;
    transport.any_thread = options_.answer_while_standing;
    options_.away_seconds = options.away_seconds;
    auto config = server_config(options_, std::move(transport));
    config.max_clients = options.max_clients;
    config.public_addresses = options.public_addresses;
    config.check_server_address = !options.public_addresses.empty();
    if (!server_->configure_before_listen(std::move(config), options.server.max_events_per_tick)) return false;
    options_.max_clients = options.max_clients;
    options_.bandwidth_kbps = options.bandwidth_kbps;
    options_.receive = options.receive;
    options_.server.max_events_per_tick = options.server.max_events_per_tick;
    options_.public_addresses = options.public_addresses;
    options_.web = options.web;
    options_.lan = options.lan;
    options_.lan_config = options.lan_config;
    return true;
}

std::unique_ptr<net::Link> Session::open_udp(const net::Address& bind, std::string& error) const {
    if (transport_server_ == nullptr || lan_ != nullptr) {
        error = lan_ != nullptr ? "a LAN session listens on its own UDP port" : "only a server session listens";
        return nullptr;
    }
    if (!network_types_stated(error)) return nullptr;
    auto udp = std::make_unique<net::UdpLink>();
    if (udp->open(bind)) return udp;
    error = "cannot bind UDP " + net::to_string(bind);
    return nullptr;
}

bool Session::open_web(const net::Address& bind, WebPorts& out, std::string& error) const {
    if (transport_server_ == nullptr) {
        error = "only a server session listens";
        return false;
    }
    if (!network_types_stated(error)) return false;
    const WebListening& web = options_.web;
    jage::net::WebListenerOptions checked = web.options;
    checked.max_clients = options_.max_clients;
    const auto open = [&](bool webtransport, net::Address at, std::uint16_t port) {
        at.port = port;
        jage::net::WebListener listener;
        if (!(webtransport ? jage::net::listen_webtransport(at, checked, listener, error) : jage::net::listen_websocket(at, checked, listener, error))) return false;
        out.links.push_back(std::move(listener.link));
        out.ports.push_back(listener.port);
        const bool named = !checked.hosts.empty() && checked.hosts.front() != "*";
        jage::net::WebEndpoint e;
        e.webtransport = webtransport;
        e.secure = webtransport;
        e.host = named ? checked.hosts.front() : "127.0.0.1";
        e.port = listener.port;
        out.endpoints.push_back(e.url() + (webtransport && checked.certificate.empty() ? "#sha-256=" + listener.certificate_sha256 : std::string()));
        return true;
    };
    if (web.websocket) {
        net::Address inner;
        if (!net::parse_address(web.websocket_bind + ":0", inner)) {
            error = "\"" + web.websocket_bind + "\" is no address the WebSocket port can listen on";
            return false;
        }
        if (!open(false, inner, *web.websocket)) return false;
    }
    return !web.webtransport || open(true, bind, *web.webtransport);
}

void Session::add_web(WebPorts&& ports) {
    for (std::size_t i = 0; i < ports.links.size(); ++i) {
        transport_server_->add_link(*ports.links[i]);
        web_links_.push_back(std::move(ports.links[i]));
        core::emit(core::Severity::Info, "net", options_.name + " listens for pages on " + ports.endpoints[i]);
        web_endpoints_.push_back(std::move(ports.endpoints[i]));
        web_ports_.push_back(ports.ports[i]);
    }
}

bool Session::listen_lan(const net::Address& bind, bool pages, std::string& error) {
    if (lan_ != nullptr || !owned_server_) {
        error = lan_ != nullptr ? "a LAN session listens on its own UDP port" : "only a server session listens";
        return false;
    }
    if (!network_types_stated(error)) return false;
    net::LanHostConfig lc = options_.lan_config;
    lc.bind = bind;
    lc.max_clients = options_.max_clients;
    lc.away_seconds = away_seconds(options_);
    net::Config transport = transport_config(options_.protocol_id, true, options_.receive);
    transport.bandwidth_kbps = options_.bandwidth_kbps;
    transport.any_thread = options_.answer_while_standing;
    net::ServerConfig settings;
    auto host = std::make_unique<net::LanHost>();
    WebPorts web;
    if (!host->open(lc, std::move(transport), settings, error) || (pages && !open_web(bind, web, error))) return false;
    if (!server_->configure_before_listen(std::move(settings), options_.server.max_events_per_tick)) {
        error = "a LAN session starts its LAN host before any other listener";
        return false;
    }
    lan_ = std::move(host);
    lan_->attach(*owned_server_);
    ensure_in_process_link();
    add_web(std::move(web));
    return true;
}

bool Session::listen_udp(const net::Address& bind, std::string& error) {
    if (options_.lan) return listen_lan(bind, false, error);
    std::unique_ptr<net::Link> udp = open_udp(bind, error);
    if (udp == nullptr) return false;
    transport_server_->add_link(*udp);
    links_.push_back(std::move(udp));
    ensure_in_process_link();
    return true;
}

bool Session::listen_web(const net::Address& bind, std::string& error) {
    WebPorts web;
    if (!open_web(bind, web, error)) return false;
    add_web(std::move(web));
    return true;
}

bool Session::listen(const net::Address& bind, std::string& error) {
    if (options_.lan) return listen_lan(bind, true, error);
    std::unique_ptr<net::Link> udp = open_udp(bind, error);
    WebPorts web;
    if (udp == nullptr || !open_web(bind, web, error)) return false;
    transport_server_->add_link(*udp);
    links_.push_back(std::move(udp));
    ensure_in_process_link();
    add_web(std::move(web));
    return true;
}

void Session::ensure_in_process_link() {
    if (transport_server_ == nullptr || in_process_id_ != 0) return;
    const std::uint64_t id = next_session_loopback_id();
    if (listen_loopback(detail::process_loopback_hub(), id)) in_process_id_ = id;
}

bool Session::listen_loopback(net::LoopbackHub& hub, std::uint64_t address_id) {
    if (transport_server_ == nullptr || !network_types_stated()) return false;
    auto link = std::make_unique<net::LoopbackLink>(hub, address_id);
    transport_server_->add_link(*link);
    links_.push_back(std::move(link));
    return true;
}

net::Address Session::listen_address() const {
    if (lan_ != nullptr) return lan_->game_address();
    return links_.empty() ? net::Address{} : links_.front()->local_address();
}

bool Session::listen_relay(std::uint64_t self) {
    if (!owned_server_ || options_.lan || relay_ || self == 0 || !options_.public_addresses.empty() || !network_types_stated()) return false;
    auto listener = std::make_unique<net::RelayLink>(self);
    relay_ = listener.get();
    add_link(*listener);
    links_.push_back(std::move(listener));
    return true;
}

bool Session::grant_relay(std::uint64_t peer, std::span<std::uint8_t, net::kConnectTokenBytes> token) {
    if (!owned_server_ || !relay_ || !peer || relay_->admitted(peer)) return false;
    const auto address = relay_->local_address();
    net::TokenRequest req;
    req.protocol_id = options_.protocol_id;
    req.client_id = peer;
    req.now_unix = unix_now();
    req.servers = {&address, 1};
    req.key_id = kLocalKeyId;
    net::write_claims({peer, 0, 0}, req.user_data);
    return net::issue_connect_token(local_token_key(), req, token) && relay_->admit(peer, token);
}

bool Session::connect_relay(std::uint64_t self, std::uint64_t owner, std::span<const std::uint8_t> token) {
    if (!client_ || !self) return false;
    net::ConnectToken grant;
    std::string why = "the grant is of another host";
    auto link = std::make_unique<net::RelayLink>(self);
    auto* peer = link.get();
    std::string reason;
    if (!may_connect(reason) || !check_ticket(token, grant, reason)) why = reason;
    else if (grant.server_count == 1 && grant.servers[0] == net::RelayLink::address(owner)) {
        if (!read_pending_close(reason)) why = reason;
        else if (!link->admit(owner, token) || !connect_link(token, grant, std::move(link), {})) why = "the transport refused the connect";
        else {
            relay_ = peer;
            return true;
        }
    }
    core::emit(core::Severity::Error, "replication", "the connect of " + name() + " over the relay was refused: " + why);
    return false;
}

bool Session::set_relay_exchange(const net::RelayExchange& exchange) {
    if (relay_ == nullptr) return false;
    relay_->set_exchange(exchange);
    watch_transport();
    return true;
}

void Session::revoke_relay(std::uint64_t peer) {
    if (!relay_) return;
    if (owned_server_) owned_server_->forget_pending(*relay_, net::RelayLink::address(peer));
    relay_->revoke(peer);
    if (transport_client_ && transport_client_->server_address() == net::RelayLink::address(peer)) transport_client_->close_now();
    if (!owned_server_) return;
    for (net::ClientIndex i = 0; i < owned_server_->max_clients(); ++i)
        if (owned_server_->client_address(i) == net::RelayLink::address(peer)) owned_server_->disconnect(i);
}

net::Address Session::in_process_address() const noexcept {
    return in_process_id_ != 0 ? net::Address::local(in_process_id_) : net::Address{};
}

void Session::add_link(net::Link& link) {
    if (transport_server_ != nullptr) transport_server_->add_link(link);
}

bool Session::may_connect(std::string& why) const {
    if (transport_client_ == nullptr) {
        why = "it is no client";
        return false;
    }
    switch (transport_client_->state()) {
        case net::ClientState::SendingRequest:
        case net::ClientState::SendingResponse: why = "its connection is still connecting"; return false;
        case net::ClientState::Connected: why = "its connection is still connected"; return false;
        case net::ClientState::Disconnecting: why = "its connection is still closing"; return false;
        case net::ClientState::Disconnected: break;
    }
    return network_types_stated(why);
}

bool Session::read_pending_close(std::string& why) {
    if (!connected_once_ || client_ == nullptr || transport_client_ == nullptr || transport_client_->state() != net::ClientState::Disconnected) return true;
    const ecs::Entity c = client_->connection();
    const auto unread = [&] { return world_->alive(c) && world_->get_read<NetConnection>(c)->state != NetLinkState::Disconnected; };
    if (!unread()) return true;
    client_->read_close();
    if (!unread()) return true;
    why = "its loss is not read yet: update the world once";
    return false;
}

bool Session::connect(std::span<const std::uint8_t> token, std::unique_ptr<net::Link> link, const net::Address& server) {
    std::string why;
    net::ConnectToken parsed;
    if (!may_connect(why) || link == nullptr || !check_ticket(token, parsed, why) || !read_pending_close(why)) return false;
    return connect_link(token, parsed, std::move(link), server);
}

bool Session::connect_simulated(std::span<const std::uint8_t> token, std::unique_ptr<net::Link> inner, const net::SimProfile& outgoing,
                                const net::SimProfile& incoming, std::uint64_t seed, const net::Address& server) {
    std::string why;
    net::ConnectToken parsed;
    if (!may_connect(why) || inner == nullptr || !check_ticket(token, parsed, why) || !read_pending_close(why)) return false;
    net::SimulatedLink* sim = nullptr;
    auto link = behind_simulator(std::move(inner), {outgoing, incoming, seed}, sim);
    return connect_link(token, parsed, std::move(link), server, sim);
}

std::unique_ptr<net::Link> Session::behind_simulator(std::unique_ptr<net::Link> inner, const net::SimPath& path, net::SimulatedLink*& sim) {
    auto link = std::make_unique<detail::OwnedSimulatedLink>(std::move(inner), path.outgoing, path.incoming, path.seed, [this] { return now(); });
    sim = &link->simulated();
    return link;
}

bool Session::set_simulated_profile(const net::SimProfile& outgoing, const net::SimProfile& incoming) {
    if (simulated_link_ == nullptr) return false;
    simulated_link_->set_profiles(outgoing, incoming);
    return true;
}

bool Session::check_ticket(std::span<const std::uint8_t> token, net::ConnectToken& parsed, std::string& error) {
    if (!net::parse_connect_token(token, parsed) || parsed.server_count == 0) {
        client_->clear_version_refusal();
        error = "not a connect token";
        return false;
    }
    if (client_->check_protocol(options_.protocol_id, parsed.protocol_id)) return true;
    error = client_->version_refusal_text();
    return false;
}

bool Session::connect_link(std::span<const std::uint8_t> token, const net::ConnectToken& parsed, std::unique_ptr<net::Link> link,
                           const net::Address& server, net::SimulatedLink* sim) {
    if (client_ == nullptr || transport_client_ == nullptr || link == nullptr) return false;
    end_lan_join();
    const bool was_beyond = beyond_;
    const std::uint64_t was_server = peer_server_;
    const net::Address was_address = peer_address_;
    if (options_.real_clock_beyond_process) {
        const net::Address to = server.valid() ? server : parsed.servers[0];
        const std::uint64_t here = in_process_server(to);
        peer_address_ = to;
        follow(here == 0, here);
    }
    relay_ = nullptr;
    web_peer_port_ = 0;
    simulated_link_ = sim;
    keep_alive_.reset();
    transport_client_->rebind(*link);
    link_ = std::move(link);
    const ecs::Entity c = client_->connection();
    if (world_->alive(c) && world_->get_read<NetConnection>(c)->state == NetLinkState::Disconnected) client_->begin_rejoin();
    client_->discard_arrivals();
    std::span<const std::uint8_t> version;
    version_waits_ = scripting::after_unit_load([](void* self) { static_cast<Session*>(self)->send_waiting_version(); }, this);
    if (version_waits_) client_->hold_version();
    else version = client_->prepare_version();
    const std::int64_t at = now();
    pinned_now_ = at;
    const bool ok = transport_client_->connect_with(token, at, server, kChannelReliable, version);
    pinned_now_ = -1;
    if (ok) {
        connected_once_ = true;
        watch_transport();
        return true;
    }
    simulated_link_ = nullptr;
    if (options_.real_clock_beyond_process) {
        peer_address_ = was_address;
        follow(was_beyond, was_server);
    }
    return false;
}

// The game's units are loaded: its types and code are final, and the keep-alive thread may answer the welcome.
void Session::send_waiting_version() {
    if (!std::exchange(version_waits_, false) || transport_client_->state() == net::ClientState::Disconnected) return;
    if (!client_->version_sent()) (void)transport_client_->queue_first(kChannelReliable, client_->prepare_version());
    watch_transport();
}

bool Session::targets_in_process_server(std::span<const std::uint8_t> token) const {
    if (id_ == 0) return false;
    net::ConnectToken parsed;
    if (!net::parse_connect_token(token, parsed) || parsed.server_count == 0 || parsed.protocol_id != options_.protocol_id) return false;
    for (std::uint8_t i = 0; i < parsed.server_count; ++i) {
        if (const std::uint64_t sid = in_process_server(parsed.servers[i]); sid != 0) {
            if (const Session* target = find_session(sid); target != nullptr && target->in_process_address().valid()) return true;
        }
    }
    return false;
}

std::unique_ptr<net::Link> Session::open_token_link(const net::ConnectToken& parsed, net::Address& server_out, std::string& error) const {
    server_out = {};
    if (id_ != 0) {
        for (std::uint8_t i = 0; i < parsed.server_count; ++i) {
            if (const std::uint64_t sid = in_process_server(parsed.servers[i]); sid != 0) {
                if (const Session* target = find_session(sid); target != nullptr && target->in_process_address().valid()) {
                    server_out = target->in_process_address();
                    return std::make_unique<net::LoopbackLink>(detail::process_loopback_hub(), detail::next_client_loopback_id());
                }
            }
        }
    }
    auto udp = std::make_unique<net::UdpLink>();
    net::Address any = net::Address::ipv4(0, 0, 0, 0, 0);
    if (parsed.servers[0].kind == net::Address::Kind::IPv6) any.kind = net::Address::Kind::IPv6;
    if (!udp->open(any)) {
        error = no_udp_socket();
        return nullptr;
    }
    return udp;
}

bool Session::connect_udp(std::span<const std::uint8_t> token, std::string& error, const net::SimPath* path) {
    if (!may_connect(error)) return false;
    net::ConnectToken parsed;
    if (!check_ticket(token, parsed, error)) return false;
    net::Address in_process_to;
    std::unique_ptr<net::Link> link = open_token_link(parsed, in_process_to, error);
    if (link == nullptr) return false;
    if (!read_pending_close(error)) return false;
    net::SimulatedLink* sim = nullptr;
    if (path != nullptr) link = behind_simulator(std::move(link), *path, sim);
    if (!connect_link(token, parsed, std::move(link), in_process_to, sim)) {
        error = "the transport refused the connect";
        return false;
    }
    return true;
}

namespace {
// The link to a web endpoint, which waits as long for its server as the ticket says.
std::unique_ptr<net::Link> web_link_for(std::string_view endpoint, const net::ConnectToken& ticket, jage::net::WebEndpoint& to, std::string& error) {
    if (!jage::net::parse_web_endpoint(endpoint, to, error)) return nullptr;
    const int timeout_ms = std::clamp(static_cast<int>(std::min<std::uint32_t>(ticket.timeout_seconds, 60)), 1, 60) * 1000;
    return jage::net::open_web_link(to, timeout_ms, error);
}
}  // namespace

bool Session::web_connect(bool sent, const jage::net::WebEndpoint& to, std::string& error) {
    if (!sent) {
        if (error.empty()) error = "the transport refused the connect";
        return false;
    }
    if (to.host == "localhost" || to.host == "::1" || to.host.starts_with("127.")) web_peer_port_ = to.port;
    watch_transport();
    return true;
}

bool Session::connect_web(std::string_view endpoint, std::span<const std::uint8_t> token, std::string& error) {
    if (!may_connect(error)) return false;
    net::ConnectToken parsed;
    jage::net::WebEndpoint to;
    if (!check_ticket(token, parsed, error)) return false;
    std::unique_ptr<net::Link> link = web_link_for(endpoint, parsed, to, error);
    if (link == nullptr || !read_pending_close(error)) return false;
    return web_connect(connect_link(token, parsed, std::move(link), to.server_address()), to, error);
}

bool Session::switch_server(std::string_view endpoint, std::span<const std::uint8_t> token, std::string& error, NetTick from) {
    if (!jage::net::is_web_endpoint(endpoint)) return switch_server(token, error, from);
    if (client_ == nullptr) {
        error = "not a client";
        return false;
    }
    net::ConnectToken parsed;
    jage::net::WebEndpoint to;
    if (!check_ticket(token, parsed, error)) return false;
    std::unique_ptr<net::Link> link = web_link_for(endpoint, parsed, to, error);
    return link != nullptr && web_connect(switch_link(token, parsed, std::move(link), to.server_address(), nullptr, error, from), to, error);
}

bool Session::switch_server(std::span<const std::uint8_t> token, std::string& error, NetTick from, const net::SimPath* path) {
    if (client_ == nullptr) {
        error = "not a client";
        return false;
    }
    if (transport_client_ != nullptr && jage::net::is_web_address(transport_client_->server_address())) {
        error = "the connection is a web session and no web endpoint of the next server is named, only the UDP address of its ticket";
        return false;
    }
    net::ConnectToken parsed;
    if (!check_ticket(token, parsed, error)) return false;
    net::Address in_process_to;
    std::unique_ptr<net::Link> link = open_token_link(parsed, in_process_to, error);
    if (link == nullptr) return false;
    net::SimulatedLink* sim = nullptr;
    if (path != nullptr) {
        link = behind_simulator(std::move(link), *path, sim);
    } else if (simulated_link_ != nullptr) {
        // the next connection rolls dice of its own, the same ones in every run
        net::SimPath kept = simulated_link_->path();
        kept.seed = core::Rng::stream(kept.seed, "net.sim.switch", 0).next_u64();
        link = behind_simulator(std::move(link), kept, sim);
    }
    return switch_link(token, parsed, std::move(link), in_process_to, sim, error, from);
}

bool Session::switch_simulated(std::span<const std::uint8_t> token, std::unique_ptr<net::Link> inner, const net::SimProfile& outgoing, const net::SimProfile& incoming,
                               std::uint64_t seed, const net::Address& server, std::string& error, NetTick from) {
    if (client_ == nullptr || inner == nullptr) {
        error = "not a client or no link";
        return false;
    }
    net::ConnectToken parsed;
    if (!check_ticket(token, parsed, error)) return false;
    net::SimulatedLink* sim = nullptr;
    auto link = behind_simulator(std::move(inner), {outgoing, incoming, seed}, sim);
    return switch_link(token, parsed, std::move(link), server, sim, error, from);
}

bool Session::switch_link(std::span<const std::uint8_t> token, const net::ConnectToken& parsed, std::unique_ptr<net::Link> link, const net::Address& server, net::SimulatedLink* sim,
                          std::string& error, NetTick from) {
    keep_alive_.reset();
    if (!read_pending_close(error)) return false;
    // a switch after a loss is a rejoin: nothing of the lost server stays, no stand-in waits
    const ecs::Entity c = client_->connection();
    const bool lost = world_->alive(c) && world_->get_read<NetConnection>(c)->state == NetLinkState::Disconnected;
    if (!lost) client_->begin_switch(from);
    if (transport_client_ != nullptr) transport_client_->close_now();
    return connect_link(token, parsed, std::move(link), server, sim);
}

// What a join by code shares with the jobs that ask the host, one at a time; each holds it until it ends.
struct Session::LanAsking {
    std::atomic<bool> stop{false}, done{false};
    net::Address host;
    net::LanAsker asker;
    std::optional<net::LanAnswer> answer;  // none while the host said nothing
    net::LanGame game;
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    platform::WipeOnExit wipe{token.data(), token.size()};
    explicit LanAsking(const net::LanAsk& ask) : host(ask.host), asker({ask.host, ask.protocol_id, ask.join_code, ask.timeout_ms, ask.code_ms, &stop}) {}
};

void Session::end_lan_join() noexcept {
    if (asking_ != nullptr) asking_->stop.store(true, std::memory_order_relaxed);
    asking_.reset();
    lan_join_ = LanJoinState::None;
}

bool Session::join_lan(const net::Address& host, std::uint32_t join_code, std::string& error) {
    if (client_ != nullptr) client_->clear_version_refusal();
    if (!may_connect(error)) return false;
    if (host.kind != net::Address::Kind::IPv4 || host.port == 0) {
        error = "the address of a LAN host is a numeric IPv4 address with its discovery port";
        return false;
    }
    end_lan_join();
    net::LanAsk ask;
    ask.host = host;
    ask.protocol_id = options_.protocol_id;
    ask.join_code = join_code;
    ask.timeout_ms = options_.lan_ask_ms;
    asking_ = std::make_shared<LanAsking>(ask);
    lan_join_ = LanJoinState::Asking;
    ask_lan();
    return true;
}

// One step of the asking: a host that says nothing keeps no worker from the jobs that load.
void Session::ask_lan() {
    asking_->done.store(false, std::memory_order_relaxed);
    jobs::run({.name = "net.lan-join", .subsystem = "net", .fn = [a = asking_] {
        a->answer = a->asker.step(a->game, a->token);
        a->done.store(true, std::memory_order_release);
    }, .background = true, .ahead = true});
}

// The host's answer, once it is there: a granted join connects, the others say in a line why not.
void Session::read_lan_answer() {
    if (asking_ == nullptr || !asking_->done.load(std::memory_order_acquire)) return;
    if (!asking_->answer) return ask_lan();
    const std::shared_ptr<LanAsking> a = std::exchange(asking_, nullptr);
    const std::string at = net::to_string(a->host);
    const auto ends = [&](LanJoinState state, const std::string& why) {
        lan_join_ = state;
        core::emit(core::Severity::Warning, "net", name() + " did not join the LAN host at " + at + ": " + why);
    };
    switch (*a->answer) {
        case net::LanAnswer::Granted: break;
        case net::LanAnswer::WrongCode: return ends(LanJoinState::WrongCode, "it refused the join code");
        case net::LanAnswer::NoAnswer: return ends(LanJoinState::NoAnswer, "it does not answer");
        case net::LanAnswer::OtherVersion: return ends(LanJoinState::OtherVersion, "it runs another protocol version of the engine");
        case net::LanAnswer::Full: return ends(LanJoinState::Full, "it is full");
        case net::LanAnswer::Waits: return ends(LanJoinState::Waits, "it takes no join code at the moment");
        case net::LanAnswer::Stopped: lan_join_ = LanJoinState::None; return;
    }
    std::string error;
    if (!connect_udp(a->token, error)) return ends(LanJoinState::Closed, error);
    lan_join_ = LanJoinState::Connecting;
    core::emit(core::Severity::Info, "net", name() + " joins the LAN host at " + at);
}

void Session::follow_lan_join() {
    if (lan_join_ != LanJoinState::Connecting && lan_join_ != LanJoinState::Joined) return;
    const ecs::Entity c = client_->connection();
    if (!world_->alive(c)) return;
    const NetConnection now = *world_->get_read<NetConnection>(c);
    if (now.state != NetLinkState::Disconnected) {
        if (world_->has<NetInGame>(c)) lan_join_ = LanJoinState::Joined;
        return;
    }
    const bool played = std::exchange(lan_join_, LanJoinState::Closed) == LanJoinState::Joined;
    if (played) return;
    switch (now.reason) {
        case NetDisconnectReason::Denied: lan_join_ = LanJoinState::Full; break;
        case NetDisconnectReason::VersionMismatch: lan_join_ = LanJoinState::OtherVersion; break;
        case NetDisconnectReason::NotApproved: lan_join_ = LanJoinState::Refused; break;
        case NetDisconnectReason::ConnectFailed: case NetDisconnectReason::Timeout: case NetDisconnectReason::TokenExpired: lan_join_ = LanJoinState::NoAnswer; break;
        default: break;
    }
}

void Session::disconnect(NetDisconnectReason reason) {
    end_lan_join();
    if (client_ != nullptr) client_->close(reason);
    else if (transport_client_ != nullptr) transport_client_->disconnect(detail::wire_reason(reason));
}

std::uint64_t Session::steps() const noexcept { return sim_->step(); }

void Session::update_transport(std::int64_t now_ns) {
    if (simulated_link_ != nullptr) simulated_link_->flush();
    if (lan_ != nullptr) lan_->update(now_ns);
    if (transport_server_ != nullptr) transport_server_->update(now_ns);
    if (client_ != nullptr) client_->update_transport(now_ns);
    else if (transport_client_ != nullptr) transport_client_->update(now_ns);
    if (simulated_link_ != nullptr) simulated_link_->flush();
    if (options_.real_clock_beyond_process) refresh_peer();
    watch_transport();
}

// The time scale reaches every world: the steps follow the scaled clock, the transport the real one (0 pauses the
// session's simulation while its heartbeats go on)
namespace {
constexpr std::uint64_t kMaxNs = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
// a * b / d for a < d, exact through a 128-bit product (MSVC has no __int128)
std::uint64_t mul_div_below(std::uint64_t a, std::uint64_t b, std::uint64_t d) noexcept {
    const core::Mul128 p = core::mul128(a, b);
    if (p.hi == 0) return p.lo / d;
    std::uint64_t q = 0, r = p.hi;  // a < d keeps the high word below d
    for (int i = 63; i >= 0; --i) {
        const bool carry = (r >> 63) != 0;
        r = (r << 1) | ((p.lo >> i) & 1u);
        q <<= 1;
        if (carry || r >= d) {
            r -= d;
            q |= 1u;
        }
    }
    return q;
}
// span * num / den truncated toward zero, saturating at what an int64 holds
std::int64_t scale_span(std::int64_t span, std::uint64_t num, std::uint64_t den) noexcept {
    if (den == 0) return 0;
    const std::uint64_t m = span < 0 ? 0 - static_cast<std::uint64_t>(span) : static_cast<std::uint64_t>(span);
    const core::Mul128 whole = core::mul128(m / den, num);
    std::uint64_t r = whole.hi != 0 || whole.lo > kMaxNs ? kMaxNs : whole.lo;
    r += std::min(kMaxNs - r, mul_div_below(m % den, num, den));
    return span < 0 ? -static_cast<std::int64_t>(r) : static_cast<std::int64_t>(r);
}
std::int64_t saturating_add(std::int64_t a, std::int64_t b) noexcept {
    if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) return std::numeric_limits<std::int64_t>::max();
    if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) return std::numeric_limits<std::int64_t>::min();
    return a + b;
}
std::int64_t saturating_sub(std::int64_t a, std::int64_t b) noexcept {
    if (b < 0 && a > std::numeric_limits<std::int64_t>::max() + b) return std::numeric_limits<std::int64_t>::max();
    if (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b) return std::numeric_limits<std::int64_t>::min();
    return a - b;
}
}  // namespace

std::int64_t ScaledClock::now(std::int64_t real_ns, std::uint64_t n, std::uint64_t d) noexcept {
    if (real < 0) {
        real = anchor_real = real_ns;
        scaled = anchor_scaled = real_ns;
        num = n;
        den = d;
        return scaled;
    }
    if (n != num || d != den) {
        // the time up to the newest reading ran at the old scale: a new one never takes back what a reading returned
        anchor_real = real;
        anchor_scaled = scaled;
        num = n;
        den = d;
    }
    scaled = at(real_ns);
    real = real_ns;
    return scaled;
}

std::int64_t ScaledClock::at(std::int64_t real_ns) const noexcept {
    if (real < 0) return real_ns;
    return saturating_add(anchor_scaled, scale_span(saturating_sub(real_ns, anchor_real), num, den));
}

std::int64_t Session::scaled_now(std::int64_t now_ns) { return clock_.now(now_ns, sim_->paused() ? 0 : sim_->scale_num(), sim_->scale_den()); }

void Session::note_step_events(std::span<const ReceivedEvent> step) {
    update_events_.insert(update_events_.end(), step.begin(), step.end());
    unread_.insert(unread_.end(), step.begin(), step.end());
    constexpr std::size_t cap = 4096;
    if (unread_.size() > cap) unread_.erase(unread_.begin(), unread_.begin() + static_cast<std::ptrdiff_t>(unread_.size() - cap));
}

std::span<const ReceivedEvent> Session::received_since_read() noexcept {
    unread_taken_ = true;
    return unread_;
}

void Session::update(std::int64_t now_real) {
    JAGE_PROFILE_ZONE("net.session.update", "net");
    // what code outside the steps read goes; what nobody read yet stays for the next read
    if (unread_taken_) {
        unread_.clear();
        unread_taken_ = false;
    }
    read_lan_answer();
    if (options_.real_clock_beyond_process) refresh_peer();
    watch_transport();
    if (lan_ != nullptr) lan_->update(now_real);
    const std::int64_t now_ns = scaled_now(now_real);
    // frames end on floors of the real nanoseconds: a step due within one real nanosecond after this one's end is its
    const std::int64_t reach = clock_.at(now_real < std::numeric_limits<std::int64_t>::max() ? now_real + 1 : now_real);
    if (server_ != nullptr) {
        const std::uint64_t due = server_count_.due(now_ns, reach, options_.hz, 8);
        if (due == 0) transport_server_->update(now_real);
        update_events_.clear();
        for (std::uint64_t i = 0; i < due; ++i) {
            stepping_ = true;
            (void)sim_->run(1);
            stepping_ = false;
            note_step_events(server_->received());
        }
        if (options_.real_clock_beyond_process) refresh_peer();
        return;
    }
    if (simulated_link_ != nullptr) simulated_link_->flush();
    // the pose the last frame drew goes back before anything steps
    client_->present_end();
    // a paused simulation takes no step, whatever the client's target tick does (its round trip term is scaled to 0 as well, client.cpp rtt_ticks)
    const std::uint32_t due = sim_->time_scale() == 0.0 ? 0 : client_->steps_due(now_ns, reach);
    // a frame without a step notes what arrived on it; a paused client leaves it in the transport's capped queue
    if (due == 0 && sim_->time_scale() == 0.0) transport_client_->update(now_real);
    else if (due == 0) client_->take_arrivals();
    if (due == 0 && connected_once_ && transport_client_->state() == net::ClientState::Disconnected) client_->read_close();
    update_events_.clear();
    for (std::uint32_t i = 0; i < due; ++i) {
        stepping_ = true;
        (void)sim_->run(1);
        stepping_ = false;
        note_step_events(client_->received());
        if (i == 0 && due > 1 && options_.role == NetRole::Client) client_->defer_event_expiry(true);
    }
    if (due > 1 && options_.role == NetRole::Client) client_->defer_event_expiry(false);
    follow_lan_join();
    if (simulated_link_ != nullptr) simulated_link_->flush();
    if (options_.real_clock_beyond_process) refresh_peer();
    // a client's Presentation group runs once per update; a thin client presents nothing
    if (options_.role == NetRole::Client) {
        const std::int64_t frame_ns = presented_ < 0 ? 0 : now_ns - presented_;
        client_->present_begin(static_cast<double>(frame_ns) / 1e9);
        // the simulation counts real seconds and scales them itself
        const std::int64_t real_ns = presented_real_ < 0 ? 0 : now_real - presented_real_;
        if (const double part = client_->drawn_part(); part >= 0) sim_->present(real_ns, part);
        else sim_->present(real_ns);
    }
    presented_ = now_ns;
    presented_real_ = now_real;
}

namespace {
struct Registry {
    std::mutex mutex;
    std::map<std::uint64_t, std::unique_ptr<Session>> sessions;
    std::uint64_t next = 1;
};
Registry& registry() {
    static Registry& r = *new Registry();  // never destroyed: a session left at the end runs no destructor after the statics it uses
    return r;
}
}  // namespace

std::uint64_t register_session(std::unique_ptr<Session> session) {
    if (session == nullptr) return 0;
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    const std::uint64_t id = r.next++;
    session->id_ = id;
    if (session->server_ != nullptr) session->server_->set_session(id);
    if (session->client_ != nullptr) session->client_->set_session(id);
    r.sessions.emplace(id, std::move(session));
    return id;
}

Session* find_session(std::uint64_t id) noexcept {
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    const auto it = r.sessions.find(id);
    return it == r.sessions.end() ? nullptr : it->second.get();
}

Session* session_of(const ecs::World& w) noexcept {
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    for (auto& [id, s] : r.sessions)
        if (&s->world() == &w) return s.get();
    return nullptr;
}

bool destroy_session(std::uint64_t id) {
    std::unique_ptr<Session> gone;
    {
        Registry& r = registry();
        std::lock_guard lock(r.mutex);
        const auto it = r.sessions.find(id);
        if (it == r.sessions.end()) return false;
        gone = std::move(it->second);
        r.sessions.erase(it);
    }
    return true;
}

std::vector<Session*> sessions() {
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    std::vector<Session*> out;
    for (auto& [id, s] : r.sessions) out.push_back(s.get());
    return out;
}

void update_sessions(std::int64_t now_ns) {
    for (Session* s : sessions()) s->update(now_ns);
}

void update_sessions() { update_sessions(platform::monotonic_ns()); }

const net::Key& local_token_key() {
    static const net::Key key = [] {
        net::Key k{};
        net::random_bytes(k);
        return k;
    }();
    return key;
}

std::array<std::uint8_t, net::kConnectTokenBytes> local_token(std::uint64_t client_id, std::span<const net::Address> servers, std::uint64_t protocol_id) {
    std::array<std::uint8_t, net::kConnectTokenBytes> out{};
    net::TokenRequest req;
    req.protocol_id = protocol_id;
    req.client_id = client_id;
    req.now_unix = unix_now();
    req.expire_seconds = net::kMaxTokenExpireSeconds;  // a networked Play may open its worlds for minutes before the first packet
    req.timeout_seconds = net::kSilenceSeconds;
    req.servers = servers;
    req.key_id = kLocalKeyId;
    (void)net::issue_connect_token(local_token_key(), req, out);
    return out;
}

LocalHost::LocalHost(LocalHostOptions options) : options_(std::move(options)) {
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "server";
    so.hz = options_.hz;
    so.server = options_.server;
    so.clock = options_.clock;
    so.bandwidth_kbps = options_.bandwidth_kbps;
    so.max_clients = options_.max_clients != 0 ? std::max(options_.max_clients, options_.clients) : std::max<std::uint32_t>(options_.clients + 8, 16);
    server_ = std::make_unique<Session>(std::move(so));
    (void)server_->listen_loopback(hub_, 1);
    if (options_.setup) options_.setup(*server_);
    for (std::uint32_t i = 0; i < options_.clients; ++i) (void)add_client();
}

LocalHost::~LocalHost() {
    links_.clear();
    made_.reset();
    clients_.clear();
    server_.reset();
}

Session& LocalHost::add_client() JAGE_LIFETIMEBOUND {
    (void)make_client();
    return join_client();
}

Session& LocalHost::make_client() JAGE_LIFETIMEBOUND {
    SessionOptions so;
    so.role = options_.thin ? NetRole::ThinClient : NetRole::Client;
    so.name = "client " + std::to_string(next_client_);
    so.hz = options_.hz;
    so.client = options_.client;
    so.clock = options_.clock;
    made_ = std::make_unique<Session>(std::move(so));
    if (options_.setup) options_.setup(*made_);
    return *made_;
}

Session& LocalHost::join_client() JAGE_LIFETIMEBOUND {
    net::SimProfile profile;
    if (!net::sim_profile(options_.profile, profile)) profile = net::SimProfile{};
    const std::uint64_t id = 1000 + next_client_;
    std::function<std::int64_t()> clock = options_.clock ? options_.clock : std::function<std::int64_t()>([] { return platform::monotonic_ns(); });
    auto link = std::make_unique<detail::OwnedSimulatedLink>(std::make_unique<net::LoopbackLink>(hub_, id), profile, profile, options_.seed * 7919 + next_client_, clock);
    links_.push_back(&link->simulated());
    const net::Address server = net::Address::local(1);
    const auto token = local_token(next_client_, std::span<const net::Address>(&server, 1));
    (void)made_->connect(token, std::move(link));
    ++next_client_;
    clients_.push_back(std::move(made_));
    return *clients_.back();
}

void LocalHost::remove_client(std::size_t i) {
    if (i >= clients_.size()) return;
    clients_[i]->disconnect();
    clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(i));
    links_.erase(links_.begin() + static_cast<std::ptrdiff_t>(i));
}

net::SimulatedLink* LocalHost::link(std::size_t i) noexcept {
    return i < links_.size() ? links_[i] : nullptr;
}

bool LocalHost::set_profile(std::size_t i, const net::SimProfile& up, const net::SimProfile& down) {
    net::SimulatedLink* l = link(i);
    if (l == nullptr) return false;
    l->set_profiles(up, down);
    return true;
}

bool LocalHost::set_profile(std::size_t i, std::string_view profile) {
    net::SimProfile p;
    return net::sim_profile(profile, p) && set_profile(i, p, p);
}

void LocalHost::update(std::int64_t now_ns) {
    for (auto& c : clients_) c->update(now_ns);
    update_server(now_ns);
}

void LocalHost::update_server(std::int64_t now_ns) {
    for (net::SimulatedLink* l : links_) l->flush();
    server_->update(now_ns);
    for (net::SimulatedLink* l : links_) l->flush();
}

}  // namespace jage::replication
