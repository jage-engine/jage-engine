#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "net_fixture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/net/websocket.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/timing.hpp"
#include "jage/platform/time.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace p = jage::platform;

namespace {

using jage::test::kNetworkBudgetMs;
using jage::test::kNetworkBudgetNs;
constexpr std::string_view kRfcKey = "dGhlIHNhbXBsZSBub25jZQ==";       // the handshake example of RFC 6455 section 1.3
constexpr std::string_view kRfcAccept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
constexpr std::string_view kPlayOrigin = "https://play.example";

Bytes bytes_of(std::string_view text) { return Bytes(text.begin(), text.end()); }

// The waits of a server link under test are the budget unless a test sets its own: the shared runner holds loopback traffic for seconds, and the link's timers run on the real clock.
WebSocketServerOptions patient(WebSocketServerOptions options) {
    const WebSocketServerOptions defaults;
    if (options.handshake_timeout_ms == defaults.handshake_timeout_ms) options.handshake_timeout_ms = kNetworkBudgetMs;
    if (options.idle_timeout_ms == defaults.idle_timeout_ms) options.idle_timeout_ms = kNetworkBudgetMs;
    if (options.tls_handshake_timeout_ms == defaults.tls_handshake_timeout_ms) options.tls_handshake_timeout_ms = kNetworkBudgetMs;
    return options;
}

// A transport Server over a WebSocketServerLink on a free loopback port; World only issues the connect tokens.
struct Rig {
    World world{4};
    WebSocketServerLink link;
    std::unique_ptr<Server> server;

    [[nodiscard]] bool start(const WebSocketServerOptions& options) {
        if (!link.listen("127.0.0.1", 0, patient(options))) return false;
        ServerConfig sc;
        sc.transport = world.config;
        sc.token_keys = {{0, world.key}};
        sc.public_addresses = {address()};
        sc.max_clients = 4;
        sc.connects_per_second = 1000;
        sc.unix_seconds = &fake_unix;
        server = std::make_unique<Server>(std::move(sc));
        server->add_link(link);
        return true;
    }
    [[nodiscard]] Address address() const { return Address::ipv4(127, 0, 0, 1, link.port()); }
    [[nodiscard]] std::string url() const { return std::string(link.secure() ? "wss" : "ws") + "://127.0.0.1:" + std::to_string(link.port()) + "/jage"; }
};

struct Peer {
    WebSocketClientLink link;
    std::unique_ptr<Client> client;

    [[nodiscard]] bool connect(Rig& rig, std::uint64_t client_id, std::string_view origin = {}, const p::TlsClientOptions& tls = {}, const std::string& url = {}) {
        if (!link.connect(url.empty() ? rig.url() : url, tls, kNetworkBudgetMs, origin)) return false;
        client = std::make_unique<Client>(link, rig.world.config);
        return client->connect(rig.world.token(client_id, 30, jage::test::kNetworkBudgetSeconds, {}, rig.address()), p::monotonic_ns(), link.server_address());
    }
};

struct Mailbox {
    std::array<std::vector<Bytes>, 3> messages;
    ClientIndex client = 0;
    bool connected = false;
};

template <class Endpoint>
void collect(Endpoint& endpoint, Mailbox& box) {
    Event e;
    while (endpoint.poll(e)) {
        if (e.kind == Event::Kind::Connected) {
            box.connected = true;
            box.client = e.client;
        } else if (e.kind == Event::Kind::Message && e.channel < box.messages.size()) {
            box.messages[e.channel].emplace_back(e.data.begin(), e.data.end());
        }
    }
}

// Runs both transport ends on the real clock until `done` or the deadline.
template <class Done>
bool pump(Rig& rig, Peer& peer, Mailbox& at_server, Mailbox& at_client, Done done, std::int64_t timeout_ns = kNetworkBudgetNs) {
    if (!peer.client || !rig.server) return false;
    const std::int64_t deadline = p::monotonic_ns() + timeout_ns;
    while (p::monotonic_ns() < deadline) {
        const std::int64_t now = p::monotonic_ns();
        peer.client->update(now);
        rig.server->update(now);
        collect(*rig.server, at_server);
        collect(*peer.client, at_client);
        if (done()) return true;
        p::sleep_ns(kMs);
    }
    return false;
}

template <class Done>
bool wait_for(Done done, std::int64_t timeout_ns = kNetworkBudgetNs) {
    const std::int64_t deadline = p::monotonic_ns() + timeout_ns;
    while (p::monotonic_ns() < deadline) {
        if (done()) return true;
        p::sleep_ns(kMs);
    }
    return done();
}

std::string upgrade_request(std::string_view origin, std::string_view path = "/jage") {
    std::string r = "GET " + std::string(path) + " HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + std::string(kRfcKey) +
                    "\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: jage-net-1\r\n";
    if (!origin.empty()) r += "Origin: " + std::string(origin) + "\r\n";
    return r + "\r\n";
}

// A client frame with the mask key 1 2 3 4.
Bytes masked_frame(std::uint8_t first_byte, std::span<const std::uint8_t> payload) {
    Bytes f = {first_byte, static_cast<std::uint8_t>(0x80 | payload.size()), 1, 2, 3, 4};
    for (std::size_t i = 0; i < payload.size(); ++i) f.push_back(static_cast<std::uint8_t>(payload[i] ^ static_cast<std::uint8_t>(1 + (i & 3))));
    return f;
}

bool send_bytes(p::TcpStream& s, const Bytes& b) { return s.send_all(std::span<const std::uint8_t>(b)); }

// Everything the peer sends until it closes the connection (or the budget runs out).
Bytes read_until_closed(p::TcpStream& s) {
    s.set_timeout(kNetworkBudgetMs);
    Bytes all;
    std::array<std::uint8_t, 512> buf{};
    for (;;) {
        const std::ptrdiff_t n = s.recv_some(buf);
        if (n <= 0 || all.size() > 65536) break;
        all.insert(all.end(), buf.begin(), buf.begin() + n);
    }
    return all;
}

// The clock of the server link with tight limits: it moves only when the test moves it.
std::atomic<std::int64_t> g_server_clock{1'000'000'000'000};
std::int64_t server_clock() noexcept { return g_server_clock.load(std::memory_order_relaxed); }

// Everything the peer sends until it closes the connection, moving the server's clock by `step_ns` every 50 ms of real time: a timer that clock decides fires when the server thread looks, on any host.
Bytes read_until_closed_stepping(p::TcpStream& s, std::int64_t step_ns) {
    s.set_timeout(50);
    Bytes all;
    std::array<std::uint8_t, 512> buf{};
    for (int i = 0; i < kNetworkBudgetMs / 50 && all.size() <= 65536; ++i) {  // the budget of real time at most
        g_server_clock.fetch_add(step_ns);
        const std::ptrdiff_t n = s.recv_some(buf);
        if (n == 0) break;
        if (n > 0) all.insert(all.end(), buf.begin(), buf.begin() + n);
    }
    return all;
}

// The HTTP response head, read byte by byte so nothing of a following frame is taken.
std::string read_head(p::TcpStream& s) {
    s.set_timeout(kNetworkBudgetMs);
    std::string head;
    std::uint8_t c = 0;
    while (head.size() < 4096 && (head.size() < 4 || head.compare(head.size() - 4, 4, "\r\n\r\n") != 0)) {
        if (s.recv_some(std::span<std::uint8_t>(&c, 1)) != 1) break;
        head += static_cast<char>(c);
    }
    return head;
}

// Upgrades with the RFC key and an allowed origin; the response head is the result.
bool upgrade(p::TcpStream& s, std::uint16_t port, std::string& head, std::string_view origin = kPlayOrigin) {
    if (!s.connect("127.0.0.1", port, kNetworkBudgetMs) || !s.send_all(upgrade_request(origin))) return false;
    head = read_head(s);
    return head.starts_with("HTTP/1.1 101");
}

// The status code of the close frame at the start of `stream`, 0 when the stream does not start with one.
int close_code(const Bytes& stream) {
    if (stream.size() < 4 || stream[0] != 0x88 || stream[1] < 2) return 0;
    return (stream[2] << 8) | stream[3];
}

// The directory with tls/localhost.p12: JAGE_ASSETS_FIXTURES, else the source tree above the build directory.
std::string tls_fixture_directory() {
    std::string dir;
    if (p::get_env("JAGE_ASSETS_FIXTURES", dir)) return dir;
    std::string up = p::executable_directory();
    for (int depth = 0; depth < 8; ++depth) {
        up = p::normalize(p::join(up, ".."));
        const std::string candidate = p::join(up, "engine/assets/tests/fixtures");
        std::vector<std::uint8_t> probe;
        if (p::read_file(p::join(candidate, "tls/localhost.p12"), probe)) return candidate;
    }
    return {};
}

// A TCP forwarder in front of a server port that holds the first bytes of each direction back, as the shared runner holds loopback segments.
class StallProxy {
public:
    StallProxy(std::uint16_t target, int hold_up_ms, int hold_down_ms) : target_(target), hold_up_ms_(hold_up_ms), hold_down_ms_(hold_down_ms) {}
    ~StallProxy() { stop(); }
    [[nodiscard]] bool start() {
        if (!listener_.listen("127.0.0.1", 0)) return false;
        accept_ = std::make_unique<jage::test::Thread>([this] { accept_loop(); });
        return true;
    }
    [[nodiscard]] std::uint16_t port() const noexcept { return listener_.port(); }
    void stop() {
        stop_.store(true);
        if (accept_) { accept_->join(); accept_.reset(); }
    }

private:
    struct Leg {
        Bytes held;
        std::int64_t release_ns = 0;
        bool first = true, eof = false;
    };

    void forward(p::TcpStream& from, p::TcpStream& to, Leg& leg, int hold_ms) {
        std::array<std::uint8_t, 4096> buf{};
        if (!leg.eof && from.wait_readable(1)) {
            const std::ptrdiff_t n = from.recv_some(buf);
            if (n <= 0) {
                leg.eof = true;
            } else {
                if (leg.first) {
                    leg.first = false;
                    leg.release_ns = p::monotonic_ns() + std::int64_t{hold_ms} * 1'000'000;
                }
                leg.held.insert(leg.held.end(), buf.begin(), buf.begin() + n);
            }
        }
        if (!leg.held.empty() && p::monotonic_ns() >= leg.release_ns) {
            if (!to.send_all(std::span<const std::uint8_t>(leg.held))) leg.eof = true;
            leg.held.clear();
        }
    }

    void pump(const std::shared_ptr<p::TcpStream>& client, const std::shared_ptr<p::TcpStream>& server) {
        Leg up, down;
        while (!stop_.load() && !(up.eof && up.held.empty()) && !(down.eof && down.held.empty())) {
            forward(*client, *server, up, hold_up_ms_);
            forward(*server, *client, down, hold_down_ms_);
        }
        client->close();
        server->close();
    }

    void accept_loop() {
        std::vector<std::unique_ptr<jage::test::Thread>> pumps;
        while (!stop_.load()) {
            auto client = std::make_shared<p::TcpStream>();
            if (!listener_.accept(*client, 50)) continue;
            auto server = std::make_shared<p::TcpStream>();
            if (!server->connect("127.0.0.1", target_, kNetworkBudgetMs)) continue;
            pumps.push_back(std::make_unique<jage::test::Thread>([this, client, server] { pump(client, server); }));
        }
        for (auto& t : pumps) t->join();
    }

    p::TcpListener listener_;
    std::unique_ptr<jage::test::Thread> accept_;
    std::atomic<bool> stop_{false};
    std::uint16_t target_;
    int hold_up_ms_, hold_down_ms_;
};

}  // namespace

// Transport Server and Client over the WebSocket links: token handshake, reliable, unreliable and fragmented messages.
JAGE_TEST(websocket, transport_over_websocket) {
    Rig rig;
    check(rig.start({}), "the server link listens on a free port");
    if (!rig.server) return;
    check(rig.link.port() != 0 && !rig.link.secure(), "a plain ws listener reports its port");
    Peer peer;
    check(peer.connect(rig, 7), "the client link upgrades and the token handshake starts");
    if (!peer.client) return;
    check(peer.link.connected(), "the upgraded connection is open");
    Mailbox at_server, at_client;
    check(pump(rig, peer, at_server, at_client, [&] { return peer.client->state() == ClientState::Connected && at_server.connected; }), "the transport handshake completes over WebSocket");
    check(rig.link.session_count() == 1 && rig.server->client_count() == 1, "one session, one transport client");

    const Bytes hello = bytes_of("hello over websocket");
    Bytes big(6000);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 7);
    check(peer.client->send(0, hello) == SendResult::Queued, "client reliable message queued");
    check(peer.client->send(1, bytes_of("client snapshot")) == SendResult::Queued, "client unreliable message queued");
    check(rig.server->send(at_server.client, 0, big) == SendResult::Queued, "server fragmented reliable message queued");
    check(rig.server->send(at_server.client, 1, bytes_of("server snapshot")) == SendResult::Queued, "server unreliable message queued");
    const bool traded = pump(rig, peer, at_server, at_client, [&] {
        return at_server.messages[0].size() == 1 && at_server.messages[1].size() == 1 && at_client.messages[0].size() == 1 && at_client.messages[1].size() == 1;
    });
    check(traded, "both directions deliver both kinds of message");
    check(at_server.messages[0].size() == 1 && at_server.messages[0][0] == hello, "reliable client message arrives intact");
    check(at_server.messages[1].size() == 1 && at_server.messages[1][0] == bytes_of("client snapshot"), "unreliable client message arrives intact");
    check(at_client.messages[0].size() == 1 && at_client.messages[0][0] == big, "a 6000 byte reliable message crosses as several binary messages and reassembles");
    check(at_client.messages[1].size() == 1 && at_client.messages[1][0] == bytes_of("server snapshot"), "unreliable server message arrives intact");

    const WebSocketStats server_stats = rig.link.stats(), client_stats = peer.link.stats();
    check(server_stats.upgraded == 1 && server_stats.refused == 0 && server_stats.protocol_closes == 0, "the server saw one clean upgrade");
    check(server_stats.datagrams_in > 0 && server_stats.datagrams_out > 0 && client_stats.datagrams_in > 0 && client_stats.datagrams_out > 0, "datagrams moved both ways");
    check(server_stats.datagrams_dropped == 0 && client_stats.datagrams_dropped == 0, "nothing was dropped");

    peer.client->disconnect();
    check(pump(rig, peer, at_server, at_client, [&] { return rig.server->client_count() == 0; }), "the transport disconnect reaches the server");
    peer.link.close();
    check(!peer.link.connected(), "a closed client link is not connected");
    check(wait_for([&] { return rig.link.session_count() == 0; }), "the server session ends with the client's close handshake");
    rig.link.close();
    Address from;
    std::array<std::uint8_t, kMaxDatagram> buffer{};
    check(rig.link.receive(from, buffer) < 0, "a closed server link reports failure");
}

// A loopback that holds the client's first bytes 5.5 s: a client link and a raw client still upgrade, and the server refuses nothing.
JAGE_TEST(websocket, stalled_loopback) {
    constexpr int kHoldMs = 5500;
    Rig rig;
    check(rig.start({}), "the server link listens");
    if (!rig.server) return;
    StallProxy proxy(rig.link.port(), kHoldMs, 0);
    check(proxy.start(), "the stalling proxy listens");
    std::atomic<bool> raw_upgraded{false};
    std::string raw_head;
    jage::test::Thread raw([&] {
        p::TcpStream s;
        raw_upgraded = upgrade(s, proxy.port(), raw_head);
    });
    Peer peer;
    const bool upgraded = peer.connect(rig, 7, {}, {}, "ws://127.0.0.1:" + std::to_string(proxy.port()) + "/jage");
    check(upgraded, "the client upgrades through the stalled path");
    if (!upgraded) {
        raw.join();
        check(raw_upgraded.load(), "a raw client's upgrade is answered once the stall is over");
        return;
    }
    Mailbox at_server, at_client;
    check(pump(rig, peer, at_server, at_client, [&] { return peer.client->state() == ClientState::Connected && at_server.connected; }), "the transport handshake completes behind the stall");
    check(peer.client->send(0, bytes_of("after the stall")) == SendResult::Queued, "a message is queued");
    check(pump(rig, peer, at_server, at_client, [&] { return !at_server.messages[0].empty(); }) && at_server.messages[0][0] == bytes_of("after the stall"), "it arrives");
    raw.join();
    check(raw_upgraded.load(), "a raw client's upgrade is answered once the stall is over");
    check(rig.link.stats().refused == 0, "the server did not time the stalled upgrades out");
    peer.link.close();
    proxy.stop();
}

// Broken, forbidden and abusive peers are closed, a client that behaves keeps playing, and nothing crashes.
JAGE_TEST(websocket, hostile_peers) {
    Rig rig;
    WebSocketServerOptions options;
    options.allowed_origins = {std::string(kPlayOrigin)};
    check(rig.start(options), "the server link listens with an origin allow-list");
    if (!rig.server) return;
    Peer good;
    check(!good.link.connect(rig.url(), {}, kNetworkBudgetMs), "a client without an Origin is refused by an allow-list");
    check(good.connect(rig, 21, kPlayOrigin), "a client with a listed Origin upgrades");
    if (!good.client) return;
    Mailbox at_server, at_client;
    check(pump(rig, good, at_server, at_client, [&] { return good.client->state() == ClientState::Connected; }), "the good client connects");
    const std::uint16_t port = rig.link.port();

    {  // garbage instead of an upgrade
        p::TcpStream s;
        check(s.connect("127.0.0.1", port, kNetworkBudgetMs) && s.send_all("\x16\x03\x01\x02\xff not http at all\r\n\r\n"), "garbage sent");
        const Bytes answer = read_until_closed(s);
        check(std::string(answer.begin(), answer.end()).starts_with("HTTP/1.1 400"), "garbage is answered with 400 and closed");
    }
    {  // an Origin that is not on the list
        p::TcpStream s;
        check(s.connect("127.0.0.1", port, kNetworkBudgetMs) && s.send_all(upgrade_request("https://evil.example")), "foreign origin sent");
        const Bytes answer = read_until_closed(s);
        check(std::string(answer.begin(), answer.end()).starts_with("HTTP/1.1 403"), "a foreign Origin is answered with 403 and closed");
    }
    {  // the RFC 6455 key gets the RFC's accept value, then an unmasked frame in the same packet as the request
        p::TcpStream s;
        std::string head;
        const std::string request = upgrade_request(kPlayOrigin);
        const Bytes unmasked = {0x82, 0x03, 'a', 'b', 'c'};
        Bytes both(request.begin(), request.end());
        both.insert(both.end(), unmasked.begin(), unmasked.end());
        check(s.connect("127.0.0.1", port, kNetworkBudgetMs) && send_bytes(s, both), "request with a pipelined unmasked frame sent");
        head = read_head(s);
        check(head.starts_with("HTTP/1.1 101") && head.find("Sec-WebSocket-Accept: " + std::string(kRfcAccept) + "\r\n") != std::string::npos, "the accept value is the RFC's");
        check(head.find("Sec-WebSocket-Protocol: jage-net-1\r\n") != std::string::npos, "the subprotocol is echoed");
        check(close_code(read_until_closed(s)) == 1002, "an unmasked client frame closes with 1002");
    }
    {  // a 64-bit length of 2^63
        p::TcpStream s;
        std::string head;
        check(upgrade(s, port, head), "upgrade for the 2^63 length");
        const Bytes frame = {0x82, 0xff, 0x80, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4};
        check(send_bytes(s, frame), "oversize frame header sent");
        check(close_code(read_until_closed(s)) == 1002, "a 2^63 length closes with 1002 and nothing is allocated");
    }
    {  // one byte over the datagram limit
        p::TcpStream s;
        std::string head;
        check(upgrade(s, port, head), "upgrade for the 1201 byte message");
        const Bytes frame = {0x82, 0xfe, 0x04, 0xb1, 1, 2, 3, 4};
        check(send_bytes(s, frame), "1201 byte frame header sent");
        check(close_code(read_until_closed(s)) == 1009, "a message over kMaxDatagram closes with 1009");
    }
    {  // a text frame
        p::TcpStream s;
        std::string head;
        check(upgrade(s, port, head), "upgrade for the text frame");
        const Bytes payload = {'x'};
        check(send_bytes(s, masked_frame(0x81, payload)), "text frame sent");
        check(close_code(read_until_closed(s)) == 1003, "a text frame closes with 1003");
    }
    {  // fragments, a ping between them and a close: all valid
        p::TcpStream s;
        std::string head;
        check(upgrade(s, port, head), "upgrade for the fragmented message");
        const Bytes first = {'a', 'b'}, second = {'c'}, ping = {'p'}, code = {0x03, 0xe8};
        Bytes wire = masked_frame(0x02, first);
        const Bytes pinged = masked_frame(0x89, ping), last = masked_frame(0x80, second), close = masked_frame(0x88, code);
        wire.insert(wire.end(), pinged.begin(), pinged.end());
        wire.insert(wire.end(), last.begin(), last.end());
        wire.insert(wire.end(), close.begin(), close.end());
        check(send_bytes(s, wire), "fragmented message, ping and close sent");
        const Bytes answer = read_until_closed(s);
        const Bytes pong = {0x8a, 0x01, 'p'};
        check(answer.size() >= pong.size() + 4 && std::equal(pong.begin(), pong.end(), answer.begin()), "the ping is answered with a pong of the same payload");
        check(close_code(Bytes(answer.begin() + static_cast<std::ptrdiff_t>(pong.size()), answer.end())) == 1000, "the close handshake echoes the code");
    }

    {  // limits: a connection over max_sessions, a silent connection and a silent session
        WebSocketServerLink small;
        WebSocketServerOptions limits;
        limits.max_sessions = 1;
        limits.handshake_timeout_ms = 300;
        limits.idle_timeout_ms = 400;
        limits.clock = &server_clock;
        check(small.listen("127.0.0.1", 0, limits), "a second server link listens with tight limits");
        p::TcpStream silent, second;
        check(silent.connect("127.0.0.1", small.port(), kNetworkBudgetMs) && wait_for([&] { return small.stats().accepted == 1; }), "a silent connection takes the only slot");
        check(second.connect("127.0.0.1", small.port(), kNetworkBudgetMs) && read_until_closed(second).empty(), "a connection over max_sessions is closed unanswered");
        const Bytes timed_out = read_until_closed_stepping(silent, 301 * kMs);
        check(std::string(timed_out.begin(), timed_out.end()).starts_with("HTTP/1.1 408"), "no request within the handshake timeout is answered with 408");
        p::TcpStream idle;
        std::string head;
        check(upgrade(idle, small.port(), head, {}), "a client without an Origin upgrades where no allow-list is set");
        check(close_code(read_until_closed_stepping(idle, 401 * kMs)) == 1001, "a session that sends no frame is closed with 1001");
        check(small.stats().rejected_full == 1 && small.stats().refused == 1, "one connection was rejected as full, one request timed out");
    }

    check(wait_for([&] { return rig.link.session_count() == 1; }), "only the good client's session is left");
    const WebSocketStats stats = rig.link.stats();
    check(stats.refused == 3, "three upgrades were refused: no Origin, garbage and a foreign Origin");
    check(stats.protocol_closes == 4, "four sessions were closed for breaking the protocol");
    check(stats.upgraded == 6, "the good client and five hostile sessions upgraded");

    const Bytes still_here = bytes_of("still playing");
    check(good.client->send(0, still_here) == SendResult::Queued, "the good client still sends");
    check(pump(rig, good, at_server, at_client, [&] { return !at_server.messages[0].empty(); }), "the server still serves the good client");
    check(at_server.messages[0].size() == 1 && at_server.messages[0][0] == still_here && rig.server->client_count() == 1, "its message arrives and it is still the only client");
    // the fragmented hostile message reached the inbox as one datagram the transport dropped as malformed
    check(rig.server->stats().dropped_malformed + rig.server->stats().dropped_unknown > 0, "the reassembled garbage datagram reached the transport and was dropped there");
}

// A session whose client never joined ends by the idle limit; a joined client that is silent keeps it until the transport lets him go.
JAGE_TEST(websocket, the_idle_limit_is_for_sessions_without_a_joined_client) {
    WebSocketServerLink link;
    WebSocketServerOptions options;
    options.clock = &server_clock;
    check(link.listen("127.0.0.1", 0, options), "the server link listens");
    p::TcpStream player, stranger;
    std::string head;
    check(upgrade(player, link.port(), head) && upgrade(stranger, link.port(), head), "two sessions open");
    std::array<std::uint8_t, kMaxDatagram> in{};
    Address from;
    const Bytes hello = {'h', 'i'};
    check(send_bytes(player, masked_frame(0x82, hello)) && wait_for([&] { return link.receive(from, in) == 2; }), "one of them speaks");
    link.joined(from);
    check(close_code(read_until_closed_stepping(stranger, std::int64_t{options.idle_timeout_ms + 1000} * kMs)) == 1001, "the other one is closed as idle");
    g_server_clock.fetch_add(std::int64_t{kAwaySeconds} * 1000 * kMs);
    player.set_timeout(500);
    std::array<std::uint8_t, 64> out{};
    check(player.recv_some(out) < 0 && link.session_count() == 1, "the joined one hears no close");
    check(send_bytes(player, masked_frame(0x82, hello)) && wait_for([&] { return link.receive(from, in) == 2; }), "and is heard when it is back");
    link.disconnected(from);
    check(close_code(read_until_closed(player)) == 1000, "it ends when the transport lets its client go");
}

namespace {
struct Recorder final : WebSocketFrameSink {
    std::vector<Bytes> messages, pings;
    std::uint16_t code = 0;
    bool closed = false, failure = false;
    void message(std::span<const std::uint8_t> d) override { messages.emplace_back(d.begin(), d.end()); }
    void ping(std::span<const std::uint8_t> payload) override { pings.emplace_back(payload.begin(), payload.end()); }
    void close(std::uint16_t c, bool f, std::string_view) override { closed = true; code = c; failure = f; }
};
}  // namespace

// The upgrade check and the frame reader on bytes, the code the links run on their sockets and the fuzz harnesses drive.
JAGE_TEST(websocket, upgrade_and_frames_from_bytes) {
    WebSocketServerOptions options;
    options.allowed_origins = {std::string(kPlayOrigin)};
    std::string accept;
    bool sub = false;
    check(websocket_upgrade_status(upgrade_request(kPlayOrigin), options, accept, sub) == 0 && accept == kRfcAccept && sub, "the RFC key upgrades with its accept value and the subprotocol");
    check(websocket_upgrade_status(upgrade_request("https://evil.example"), options, accept, sub) == 403, "a foreign Origin is 403");
    check(websocket_upgrade_status(upgrade_request(kPlayOrigin, "/other"), options, accept, sub) == 404, "another path is 404");
    check(websocket_upgrade_status("GET /jage HTTP/1.1\r\nHost: x\r\n\r\n", options, accept, sub) == 426, "no Upgrade header is 426");
    check(websocket_upgrade_status("GET /jage HTTP/1.1\r\nHost: x\r\n", options, accept, sub) == 400, "a block without its empty line is 400");
    // two fragments of one message, a ping, a binary message, then a close with a code: everything before the close is reported
    const Bytes a = {'a', 'b'}, b = {'c'}, ping = {'p'}, close = {0x03, 0xe8};
    Bytes in = masked_frame(0x02, a);
    for (const Bytes& f : {masked_frame(0x80, b), masked_frame(0x89, ping), masked_frame(0x82, b), masked_frame(0x88, close), masked_frame(0x82, a)}) in.insert(in.end(), f.begin(), f.end());
    WebSocketFrameReader server(true);
    Recorder r;
    const std::size_t used = server.consume(in, r);
    check(r.messages.size() == 2 && r.messages[0] == Bytes({'a', 'b', 'c'}) && r.messages[1] == b && r.pings.size() == 1 && r.pings[0] == ping, "fragments reassemble, pings and messages are reported");
    check(r.closed && !r.failure && r.code == 1000 && server.stopped() && used == in.size() - masked_frame(0x82, a).size(), "the close ends the reading");
    // a cut frame waits for its rest; an unmasked client frame fails with 1002
    WebSocketFrameReader cut(true);
    Recorder rc;
    const Bytes whole = masked_frame(0x82, a);
    Bytes part(whole.begin(), whole.begin() + 4);
    check(cut.consume(part, rc) == 0 && rc.messages.empty() && !cut.stopped(), "a cut frame consumes nothing");
    Bytes unmasked = {0x82, 0x01, 'x'};
    WebSocketFrameReader strict(true);
    Recorder rs;
    check(strict.consume(unmasked, rs) == 0 && rs.closed && rs.failure && rs.code == 1002 && strict.stopped(), "an unmasked client frame fails with 1002");
    // a client reads unmasked frames
    WebSocketFrameReader client(false);
    Recorder rcl;
    Bytes server_frame = {0x82, 0x02, 'h', 'i'};
    check(client.consume(server_frame, rcl) == 4 && rcl.messages.size() == 1 && rcl.messages[0] == Bytes({'h', 'i'}), "a client reads a server's frame");
}

namespace {
std::mutex g_log_mutex;
std::string g_log;
void capture_log(const jage::core::Diagnostic& d, void*) {
    const std::lock_guard<std::mutex> lock(g_log_mutex);
    g_log.append(d.message);
    g_log.push_back('\n');
}
}  // namespace

// A refused upgrade logs the request line only once it parsed (no control characters), else a constant: never the peer's bytes.
JAGE_TEST(websocket, a_refused_upgrade_never_logs_raw_peer_bytes) {
    Rig rig;
    WebSocketServerOptions options;
    options.allowed_origins = {std::string(kPlayOrigin)};
    check(rig.start(options), "the server link listens");
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&capture_log, nullptr);
    const std::uint16_t port = rig.link.port();
    for (const std::string& request : {std::string("GET /ja\x1b[31mge HTTP/1.1\r\nHost: x\r\n\r\n"), std::string("GET /jage HTTP/1.1\r\nHost: x\x1b]0;title\x07\r\n\r\n"), upgrade_request(kPlayOrigin, "/other")}) {
        p::TcpStream s;
        check(s.connect("127.0.0.1", port, kNetworkBudgetMs) && s.send_all(request), "request sent");
        const Bytes answer = read_until_closed(s);
        const std::string text(answer.begin(), answer.end());
        check(text.starts_with("HTTP/1.1 400") || text.starts_with("HTTP/1.1 404"), "the upgrade is refused");
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
    const std::lock_guard<std::mutex> lock(g_log_mutex);
    check(g_log.find('\x1b') == std::string::npos && g_log.find('\x07') == std::string::npos, "no control character of the peer reached the log");
    check(g_log.find("upgrade refused: malformed request") != std::string::npos, "an unparsable head is logged as malformed");
    check(g_log.find("upgrade refused: GET /other HTTP/1.1") != std::string::npos, "a parsed head is logged by its request line");
}

// wss through the platform's TLS with a pinned certificate; without a TLS listener the server refuses.
JAGE_TEST(websocket, wss) {
    if (!p::tls_listener_available()) {
        WebSocketServerLink link;
        WebSocketServerOptions options;
        options.pkcs12 = {1, 2, 3};
        check(!link.listen("127.0.0.1", 0, options) && link.port() == 0, "wss does not listen without a TLS listener");
        WebSocketClientLink client;
        check(!client.connect("wss://127.0.0.1:1/jage"), "a wss client that reaches no server fails cleanly");
        return;
    }
    const std::string fixtures = tls_fixture_directory();
    std::vector<std::uint8_t> bundle;
    std::string pin_text;
    check(!fixtures.empty() && p::read_file(p::join(fixtures, "tls/localhost.p12"), bundle) && p::read_text(p::join(fixtures, "tls/localhost.sha256"), pin_text), "the TLS fixture is found");
    if (bundle.empty() || pin_text.size() < 64) return;
    if (!jage::test::tls_keys_storable(bundle)) return;
    Rig rig;
    WebSocketServerOptions options;
    options.pkcs12 = bundle;
    options.pkcs12_password = "jage-test";
    check(rig.start(options) && rig.link.secure(), "the server link listens with TLS");
    if (!rig.server) return;
    p::TlsClientOptions pinned;
    pinned.pinned_sha256 = pin_text.substr(0, 64);
    p::TlsClientOptions wrong;
    wrong.pinned_sha256 = std::string(64, '0');
    Peer stranger;
    check(!stranger.link.connect(rig.url(), wrong, kNetworkBudgetMs), "a client with another pin refuses the certificate");
    Peer peer;
    check(peer.connect(rig, 5, {}, pinned), "a client with the pinned certificate upgrades");
    if (!peer.client) return;
    Mailbox at_server, at_client;
    check(pump(rig, peer, at_server, at_client, [&] { return peer.client->state() == ClientState::Connected && at_server.connected; }), "the transport handshake completes over wss");
    check(peer.client->send(0, bytes_of("over tls")) == SendResult::Queued && rig.server->send(at_server.client, 0, bytes_of("back over tls")) == SendResult::Queued, "messages queued");
    check(pump(rig, peer, at_server, at_client, [&] { return !at_server.messages[0].empty() && !at_client.messages[0].empty(); }), "messages cross both ways");
    check(!at_server.messages[0].empty() && !at_client.messages[0].empty() && at_server.messages[0][0] == bytes_of("over tls") && at_client.messages[0][0] == bytes_of("back over tls"), "they arrive intact");
    peer.link.close();
    check(wait_for([&] { return rig.link.session_count() == 0; }), "the TLS session ends with the close handshake");
}

// Concurrent TlsListener + TlsStream burst exercising pinned verify, state handlers, send/recv, and close-drain.
JAGE_TEST(websocket, wss_concurrent_tls_streams_round_trip) {
    if (!p::tls_listener_available()) return;
    const std::string fixtures = tls_fixture_directory();
    std::vector<std::uint8_t> bundle;
    std::string pin_text;
    check(!fixtures.empty() && p::read_file(p::join(fixtures, "tls/localhost.p12"), bundle) && p::read_text(p::join(fixtures, "tls/localhost.sha256"), pin_text), "the TLS fixture is found");
    if (bundle.empty() || pin_text.size() < 64) return;
    if (!jage::test::tls_keys_storable(bundle)) return;
    p::TlsListener listener;
    std::string error;
    check(listener.listen("127.0.0.1", 0, bundle, "jage-test", error) && listener.port() != 0, "the TLS listener opens");
    if (listener.port() == 0) return;
    const std::uint16_t port = listener.port();
    constexpr int kClients = 4;
    std::atomic<int> server_ok{0};
    std::atomic<bool> clients_done{false};
    // accepts until the clients are done and counts them by their requests: a client refusing the pin after its handshake is a stream too
    std::thread server([&] {
        std::vector<std::thread> workers;
        while (!clients_done.load(std::memory_order_acquire)) {
            p::TlsStream accepted;
            if (!listener.accept(accepted, 100)) continue;
            workers.emplace_back([s = std::move(accepted), &server_ok]() mutable {
                s.set_timeout(5000);
                std::array<std::uint8_t, 64> buf{};
                const std::ptrdiff_t n = s.recv_some(buf);
                if (n > 0 && s.send_all(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)))) {
                    server_ok.fetch_add(1, std::memory_order_relaxed);
                }
                s.close();
            });
        }
        for (auto& w : workers) w.join();
    });
    p::TlsClientOptions pinned;
    pinned.pinned_sha256 = pin_text.substr(0, 64);
    p::TlsClientOptions wrong;
    wrong.pinned_sha256 = std::string(64, '0');
    p::TlsStream rejected;
    check(!rejected.connect("127.0.0.1", port, wrong, 3000), "wrong pin is refused");
    std::atomic<int> client_ok{0};
    std::vector<std::thread> clients;
    for (int i = 0; i < kClients; ++i) {
        clients.emplace_back([&, i] {
            p::TlsStream client;
            if (!client.connect("127.0.0.1", port, pinned, 5000)) return;
            client.set_timeout(5000);
            const std::string msg = "tls-burst-" + std::to_string(i);
            const std::span<const std::uint8_t> payload(reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
            if (!client.send_all(payload)) return;
            std::array<std::uint8_t, 64> reply{};
            const std::ptrdiff_t n = client.recv_some(reply);
            if (n == static_cast<std::ptrdiff_t>(msg.size()) && std::string_view(reinterpret_cast<const char*>(reply.data()), static_cast<std::size_t>(n)) == msg) {
                client_ok.fetch_add(1, std::memory_order_relaxed);
            }
            client.close();
        });
    }
    for (auto& c : clients) c.join();
    clients_done.store(true, std::memory_order_release);
    server.join();
    listener.close();
    check(server_ok.load() == kClients && client_ok.load() == kClients, "all concurrent TLS streams round-trip cleanly");
}

// Connections that never send a request hold session slots only until the upgrade's handshake timeout of the server's clock: then a real
// client is served (plain ws, the listener a Linux server runs behind its TLS terminator).
JAGE_TEST(websocket, silent_connections_cannot_keep_a_client_out) {
    constexpr int kSlots = 8;
    WebSocketServerLink link;
    WebSocketServerOptions options;
    options.max_sessions = kSlots;
    options.handshake_timeout_ms = 300;
    options.clock = &server_clock;
    check(link.listen("127.0.0.1", 0, options), "a server link listens with eight slots and a 300 ms handshake timeout on its own clock");
    std::vector<p::TcpStream> silent(kSlots);
    bool connected = true;
    for (auto& s : silent) connected = s.connect("127.0.0.1", link.port(), kNetworkBudgetMs) && connected;
    check(connected && wait_for([&] { return link.stats().accepted == kSlots; }), "eight silent connections take every slot");
    p::TcpStream turned_away;
    check(turned_away.connect("127.0.0.1", link.port(), kNetworkBudgetMs) && read_until_closed(turned_away).empty() && link.stats().rejected_full == 1,
          "a client while every slot is held is closed unanswered");
    int answered = 0;
    for (auto& s : silent) {
        const Bytes reply = read_until_closed_stepping(s, 301 * kMs);
        answered += std::string(reply.begin(), reply.end()).starts_with("HTTP/1.1 408") ? 1 : 0;
    }
    check(answered == kSlots, "every silent connection is answered with 408 once the server's clock passes the handshake timeout");
    p::TcpStream client;
    std::string head;
    check(upgrade(client, link.port(), head, {}), "a real client is served after one handshake timeout of the server's clock");
    link.close();
}

// Silent and garbage TLS connections never reach accept, and above kTlsMaxPendingHandshakes the oldest is dropped: a real client's stream is
// the one accept hands over (macOS and Windows, which have a TLS listener).
JAGE_TEST(websocket, tls_accept_hands_over_finished_handshakes_only) {
    if (!p::tls_listener_available()) return;
    const std::string fixtures = tls_fixture_directory();
    std::vector<std::uint8_t> bundle;
    std::string pin_text;
    check(!fixtures.empty() && p::read_file(p::join(fixtures, "tls/localhost.p12"), bundle) && p::read_text(p::join(fixtures, "tls/localhost.sha256"), pin_text), "the TLS fixture is found");
    if (bundle.empty() || pin_text.size() < 64) return;
    if (!jage::test::tls_keys_storable(bundle)) return;
    p::TlsListener listener;
    std::string error;
    check(listener.listen("127.0.0.1", 0, bundle, "jage-test", error) && listener.port() != 0, "the TLS listener opens");
    if (listener.port() == 0) return;
    const int silent_count = p::kTlsMaxPendingHandshakes + 8;
    std::vector<p::TcpStream> silent(static_cast<std::size_t>(silent_count));
    bool connected = true;
    for (auto& s : silent) connected = s.connect("127.0.0.1", listener.port(), kNetworkBudgetMs) && connected;
    p::TcpStream garbage;
    connected = garbage.connect("127.0.0.1", listener.port(), kNetworkBudgetMs) && garbage.send_all("\x16\x03\x01\x00\x05not a client hello\r\n") && connected;
    check(connected, "eight more silent connections than the cap and one with a garbage ClientHello connect");
    p::TlsStream early;
    check(!listener.accept(early, 300), "none of them reaches accept");
    check(silent.front().wait_readable(kNetworkBudgetMs), "the oldest silent connection was dropped to stay under the cap");
    check(!silent.back().wait_readable(100), "the newest silent connection still waits for its handshake");
    p::TlsClientOptions pinned;
    pinned.pinned_sha256 = pin_text.substr(0, 64);
    p::TlsStream client;
    check(client.connect("127.0.0.1", listener.port(), pinned, kNetworkBudgetMs), "a real client finishes its handshake while the others hold their connections");
    p::TlsStream served;
    const jage::test::HangDeadline deadline;
    bool accepted = false;
    while (!accepted && deadline.open()) accepted = listener.accept(served, 100);
    check(accepted, "accept hands over the real client's stream");
    client.set_timeout(kNetworkBudgetMs);
    served.set_timeout(kNetworkBudgetMs);
    const std::string hello = "served";
    std::array<std::uint8_t, 16> got{};
    check(accepted && client.send_all(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(hello.data()), hello.size())) &&
              served.recv_some(got) == static_cast<std::ptrdiff_t>(hello.size()) && std::string_view(reinterpret_cast<const char*>(got.data()), hello.size()) == hello,
          "the accepted stream is the real client's, its handshake done");
    p::TlsStream more;
    check(!listener.accept(more, 300), "nothing else was handed over: no silent and no garbage connection");
    listener.close();
}

// With a handshake timeout of two minutes only the cap drops a silent connection, and close does not wait for one: a dropped handshake
// that never woke would hold its thread until its deadline and close would run into the hang guard.
JAGE_TEST(websocket, tls_cap_drops_and_close_returns_with_a_long_handshake_timeout) {
    if (!p::tls_listener_available()) return;
    const std::string fixtures = tls_fixture_directory();
    std::vector<std::uint8_t> bundle;
    check(!fixtures.empty() && p::read_file(p::join(fixtures, "tls/localhost.p12"), bundle), "the TLS fixture is found");
    if (bundle.empty()) return;
    if (!jage::test::tls_keys_storable(bundle)) return;
    p::TlsListener listener;
    listener.set_handshake_timeout(120000);
    std::string error;
    check(listener.listen("127.0.0.1", 0, bundle, "jage-test", error) && listener.port() != 0, "the TLS listener opens with a two minute handshake timeout");
    if (listener.port() == 0) return;
    std::vector<p::TcpStream> silent(static_cast<std::size_t>(p::kTlsMaxPendingHandshakes + 8));
    bool connected = true;
    for (auto& s : silent) connected = s.connect("127.0.0.1", listener.port(), kNetworkBudgetMs) && connected;
    check(connected, "eight more silent connections than the cap connect");
    check(silent.front().wait_readable(kNetworkBudgetMs), "the oldest is dropped by the cap, long before its handshake timeout");
    p::TlsStream none;
    check(!listener.accept(none, 300), "none of them reaches accept");
    const std::int64_t start = p::monotonic_ns();
    listener.close();
    jage::test::hang_guard("net.websocket TLS listener close with silent handshakes pending", static_cast<double>(p::monotonic_ns() - start) / 1e6, 30000, "ms");
}

// Finished handshakes that nobody accepts wait up to the cap; past it the oldest is dropped, the newest is handed over.
JAGE_TEST(websocket, tls_ready_cap_drops_the_oldest_finished_stream) {
    if (!p::tls_listener_available()) return;
    const std::string fixtures = tls_fixture_directory();
    std::vector<std::uint8_t> bundle;
    std::string pin_text;
    check(!fixtures.empty() && p::read_file(p::join(fixtures, "tls/localhost.p12"), bundle) && p::read_text(p::join(fixtures, "tls/localhost.sha256"), pin_text), "the TLS fixture is found");
    if (bundle.empty() || pin_text.size() < 64) return;
    if (!jage::test::tls_keys_storable(bundle)) return;
    p::TlsListener listener;
    std::string error;
    check(listener.listen("127.0.0.1", 0, bundle, "jage-test", error) && listener.port() != 0, "the TLS listener opens");
    if (listener.port() == 0) return;
    p::TlsClientOptions pinned;
    pinned.pinned_sha256 = pin_text.substr(0, 64);
    const int count = p::kTlsMaxPendingHandshakes + 2;
    std::vector<p::TlsStream> clients(static_cast<std::size_t>(count));
    bool sent = true;
    for (int i = 0; i < count; ++i) {
        const std::uint8_t id = static_cast<std::uint8_t>(i);
        sent = clients[static_cast<std::size_t>(i)].connect("127.0.0.1", listener.port(), pinned, kNetworkBudgetMs) && clients[static_cast<std::size_t>(i)].send_all(std::span<const std::uint8_t>(&id, 1)) && sent;
    }
    check(sent, "two more clients than the cap finish their handshakes and send their number, none accepted yet");
    // the server finishes a handshake after its client: the two oldest streams end only once the newest are ready on the server
    bool dropped = true;
    for (std::size_t i = 0; i < 2; ++i) {
        std::array<std::uint8_t, 1> any{};
        clients[i].set_timeout(kNetworkBudgetMs);
        const std::int64_t asked = p::monotonic_ns();
        dropped = clients[i].recv_some(any) <= 0 && (p::monotonic_ns() - asked) / 1000000 < kNetworkBudgetMs && dropped;
    }
    check(dropped, "the two oldest finished streams end before any accept: every newer handshake reached the server's ready list");
    std::vector<bool> seen(static_cast<std::size_t>(count), false);
    int accepted = 0;
    p::TlsStream served;
    while (listener.accept(served, 500)) {
        served.set_timeout(kNetworkBudgetMs);
        std::array<std::uint8_t, 1> id{};
        if (served.recv_some(id) == 1 && id[0] < count) seen[id[0]] = true;
        ++accepted;
        served = p::TlsStream{};
    }
    check(accepted == p::kTlsMaxPendingHandshakes, "accept hands over exactly the cap of finished streams");
    check(!seen.front() && seen.back(), "the oldest finished stream was dropped, the newest handed over");
    listener.close();
}

// Over wss the server link counts only finished handshakes as accepted, whatever the silent connections beside them.
JAGE_TEST(websocket, wss_counts_finished_handshakes_only) {
    if (!p::tls_listener_available()) return;
    const std::string fixtures = tls_fixture_directory();
    std::vector<std::uint8_t> bundle;
    std::string pin_text;
    check(!fixtures.empty() && p::read_file(p::join(fixtures, "tls/localhost.p12"), bundle) && p::read_text(p::join(fixtures, "tls/localhost.sha256"), pin_text), "the TLS fixture is found");
    if (bundle.empty() || pin_text.size() < 64) return;
    if (!jage::test::tls_keys_storable(bundle)) return;
    Rig rig;
    WebSocketServerOptions options;
    options.pkcs12 = bundle;
    options.pkcs12_password = "jage-test";
    check(rig.start(options) && rig.link.secure(), "the server link listens with TLS");
    if (!rig.server) return;
    std::vector<p::TcpStream> silent(static_cast<std::size_t>(p::kTlsMaxPendingHandshakes + 4));
    bool connected = true;
    for (auto& s : silent) connected = s.connect("127.0.0.1", rig.link.port(), kNetworkBudgetMs) && connected;
    check(connected, "more silent TLS connections than the cap connect");
    p::TlsClientOptions pinned;
    pinned.pinned_sha256 = pin_text.substr(0, 64);
    Peer peer;
    check(peer.connect(rig, 7, {}, pinned), "a real wss client upgrades beside them");
    if (!peer.client) return;
    Mailbox at_server, at_client;
    check(pump(rig, peer, at_server, at_client, [&] { return peer.client->state() == ClientState::Connected && at_server.connected; }), "and is served");
    check(rig.link.stats().accepted == 1 && rig.link.session_count() == 1, "accepted counts the one finished handshake; the silent connections hold no session");
}

// A TLS connection that never finishes its handshake is dropped after tls_handshake_timeout_ms and holds no session.
JAGE_TEST(websocket, wss_handshake_timeout) {
    if (!p::tls_listener_available()) return;
    const std::string fixtures = tls_fixture_directory();
    std::vector<std::uint8_t> bundle;
    check(!fixtures.empty() && p::read_file(p::join(fixtures, "tls/localhost.p12"), bundle), "the TLS fixture is found");
    if (bundle.empty()) return;
    Rig rig;
    WebSocketServerOptions options;
    options.pkcs12 = bundle;
    options.pkcs12_password = "jage-test";
    options.tls_handshake_timeout_ms = 1000;
    WebSocketServerLink invalid;
    WebSocketServerOptions refused = options;
    refused.tls_handshake_timeout_ms = 0;
    check(!invalid.listen("127.0.0.1", 0, refused), "a handshake timeout below 1 is refused");
    if (!jage::test::tls_keys_storable(bundle)) return;
    check(rig.start(options) && rig.link.secure(), "the server link listens with TLS and a one second handshake timeout");
    if (!rig.server) return;
    // the best of up to five drops: one stalled attempt on a loaded host does not decide, and a miss measures them all again
    jage::test::timing_bound("net.websocket silent connection drop", jage::test::Bound::Below, 5000, "ms (dropped after the handshake timeout, 10 s with the platform's default)", [&] {
        std::int64_t fastest_ms = -1;
        for (int attempt = 0; attempt < 5 && (fastest_ms < 0 || fastest_ms >= 5000); ++attempt) {
            p::TcpStream silent;
            check(silent.connect("127.0.0.1", rig.link.port(), kNetworkBudgetMs), "a silent client connects");
            silent.set_timeout(20000);
            const std::int64_t start = p::monotonic_ns();
            std::array<std::uint8_t, 16> reply{};
            const std::ptrdiff_t n = silent.recv_some(reply);
            const std::int64_t took_ms = (p::monotonic_ns() - start) / 1'000'000;
            check(n <= 0, "the connection is closed or reset, never answered");
            if (n < 0) jage::test::hang_guard("net.websocket the server's drop, not the client's own timeout", static_cast<double>(took_ms), 19000, "ms");
            fastest_ms = fastest_ms < 0 ? took_ms : std::min(fastest_ms, took_ms);
        }
        return static_cast<double>(fastest_ms);
    });
    check(rig.link.session_count() == 0 && rig.link.stats().upgraded == 0, "it held no session");
}
