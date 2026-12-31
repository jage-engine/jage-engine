#include <array>
#include <atomic>
#include <string>
#include <vector>

#include "jage/net/web_link.hpp"
#include "net_fixture.hpp"
#include "web/host_name.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/net/quic.hpp"
#include "jage/net/transport.hpp"
#include "jage/net/websocket.hpp"
#include "jage/net/webtransport.hpp"
#include "jage/platform/net.hpp"
#include "jage/test/timing.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace platform = jage::platform;
namespace web = jage::net;

namespace {

const std::string kPin(64, 'a');

web::WebListenerOptions lists(std::vector<std::string> hosts, std::vector<std::string> origins) {
    web::WebListenerOptions o;
    o.hosts = std::move(hosts);
    o.origins = std::move(origins);
    return o;
}

struct Player {
    std::unique_ptr<web::WebLink> link;
    std::unique_ptr<Client> client;
};

// A transport server with one web listener; every page of https://play.example addresses it as "localhost".
struct WebRig {
    Key key = test_key(5);
    web::WebListener listener;
    std::unique_ptr<Server> server;
    Config transport;
    std::uint32_t timeout_seconds = jage::test::kNetworkBudgetSeconds;
    std::int64_t server_ahead = 0, player_ahead = 0;  // of the real time, once their peer stood (hears)

    bool start(bool webtransport, const web::WebListenerOptions& options) {
        std::string error;
        const Address bind = Address::ipv4(127, 0, 0, 1, 0);
        if (!(webtransport ? web::listen_webtransport(bind, options, listener, error) : web::listen_websocket(bind, options, listener, error))) return false;
        ServerConfig sc;
        sc.token_keys = {{0, key}};
        sc.public_addresses = {Address::local(1)};
        sc.transport = transport;
        server = std::make_unique<Server>(std::move(sc));
        server->add_link(*listener.link);
        return true;
    }
    [[nodiscard]] std::string endpoint(bool webtransport, std::string_view host) const {
        return std::string(webtransport ? "https://" : "ws://") + std::string(host) + ":" + std::to_string(listener.port) + (webtransport ? "/jage#sha-256=" + listener.certificate_sha256 : "/jage");
    }
    void serve() { server->update(platform::monotonic_ns() + server_ahead); }
    void play(Player& player) { player.client->update(platform::monotonic_ns() + player_ahead); }
    // Steps the server, and `player` with it, until `done` or the budget ran out.
    template <class Done>
    bool run(Player* player, Done done) {
        const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
        while (platform::monotonic_ns() < end) {
            if (player != nullptr && player->client != nullptr) play(*player);
            serve();
            if (done()) return true;
            platform::sleep_ns(200'000);
        }
        return false;
    }
    // The state a client over `text` ends in: connected, or its web session closed with `why`.
    bool join(const std::string& text, std::string& why) {
        Player player;
        return enter(text, player, why);
    }
    bool enter(const std::string& text, Player& player, std::string& why) {
        web::WebEndpoint endpoint;
        if (!web::parse_web_endpoint(text, endpoint, why)) return false;
        player.link = web::open_web_link(endpoint, jage::test::kNetworkBudgetMs, why);
        if (player.link == nullptr) return false;
        player.client = std::make_unique<Client>(*player.link, transport);
        std::array<std::uint8_t, kConnectTokenBytes> token{};
        const Address named = Address::local(1);
        TokenRequest r;
        r.client_id = 7;
        r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
        r.timeout_seconds = timeout_seconds;
        r.servers = std::span<const Address>(&named, 1);
        if (!issue_connect_token(key, r, token) || !player.client->connect(token, platform::monotonic_ns(), endpoint.server_address())) return false;
        (void)run(&player, [&] { return player.client->state() == ClientState::Connected || player.link->state() == web::WebLink::State::Closed; });
        why = player.link->failure();
        return player.client->state() == ClientState::Connected;
    }
};

// The status a WebSocket listener answers an upgrade with; an upgraded session stays open in `held`.
std::string status_of(std::uint16_t port, std::string_view headers, std::vector<platform::TcpStream>& held) {
    platform::TcpStream s;
    const std::string request = "GET /jage HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n" + std::string(headers) + "\r\n";
    if (!s.connect("127.0.0.1", port, jage::test::kNetworkBudgetMs) || !s.send_all(request)) return "none";
    s.set_timeout(jage::test::kNetworkBudgetMs);
    std::array<std::uint8_t, 12> line{};
    for (std::size_t n = 0; n < line.size();) {
        const std::ptrdiff_t got = s.recv_some(std::span<std::uint8_t>(line).subspan(n));
        if (got <= 0) return "none";
        n += static_cast<std::size_t>(got);
    }
    held.push_back(std::move(s));
    return std::string(line.begin() + 9, line.end());
}

int upgrade(std::string_view host, std::string_view origin, const WebSocketServerOptions& options) {
    std::string request = "GET /jage HTTP/1.1\r\nHost: " + std::string(host) + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n";
    if (!origin.empty()) request += "Origin: " + std::string(origin) + "\r\n";
    std::string accept;
    bool subprotocol = false;
    return websocket_upgrade_status(request + "\r\n", options, accept, subprotocol);
}

}  // namespace

JAGE_TEST(web, endpoints) {
    web::WebEndpoint e;
    std::string error;
    check(web::parse_web_endpoint("wss://play.example", e, error) && !e.webtransport && e.secure && e.host == "play.example" && e.port == 443 && e.url() == "wss://play.example:443/jage", "wss:// takes port 443 and /jage");
    check(web::parse_web_endpoint("WS://127.0.0.1:9000/zone?a=1", e, error) && !e.secure && e.port == 9000 && e.path == "/zone?a=1", "ws:// with a port, a path and a query");
    check(web::parse_web_endpoint("https://[::1]:4433/jage#sha-256=" + kPin + "," + kPin, e, error) && e.webtransport && e.host == "::1" && e.certificate_hashes.size() == 2 && e.certificate_hashes[0][31] == 0xaa &&
              e.url() == "https://[::1]:4433/jage",
          "https:// with an IPv6 host and two pins, which never reach the URL");
    check(web::is_web_address(e.server_address()) && !web::is_web_address(Address::local(1)), "its server address is a web address");
    for (const char* bad : {"udp://127.0.0.1:1", "wss://", "wss://user:word@play.example", "wss://play.example:0", "wss://play.example:70000", "wss://play .example", "https://play.example#sha-256=12",
                            "https://play.example#md5=12", "wss://play.example#sha-256=12", "https://[::1]x"})
        check(!web::parse_web_endpoint(bad, e, error) && error.starts_with("the web endpoint is refused: "), bad);
    check(!web::is_web_endpoint("127.0.0.1:7777") && !web::is_web_endpoint("udp://127.0.0.1:7777") && web::is_web_endpoint("https://play.example"), "the scheme alone decides what a web endpoint is");
}

JAGE_TEST(web, a_websocket_upgrade_checks_the_name_and_the_origin) {
    WebSocketServerOptions o;
    o.allowed_hosts = {"play.example", "::1"};
    o.allowed_origins = {"https://play.example"};
    check(upgrade("play.example:443", "https://play.example", o) == 0 && upgrade("PLAY.example.", "https://play.example", o) == 0 && upgrade("[::1]:8443", "https://play.example", o) == 0,
          "a listed name passes with any port, in any case, with the root's dot");
    check(upgrade("other.example", "https://play.example", o) == 421 && upgrade("play.example.evil.example", "https://play.example", o) == 421, "another name is 421");
    check(upgrade("play.example", "https://evil.example", o) == 403 && upgrade("play.example", "", o) == 403, "another origin or none is 403");
}

JAGE_TEST(web, a_listener_names_its_hosts_and_origins) {
    const Address bind = Address::ipv4(127, 0, 0, 1, 0);
    for (const bool webtransport : {false, true}) {
        web::WebListener listener;
        const auto listens = [&](std::vector<std::string> hosts, std::vector<std::string> origins) {
            std::string error;
            const web::WebListenerOptions o = lists(std::move(hosts), std::move(origins));
            return webtransport ? web::listen_webtransport(bind, o, listener, error) : web::listen_websocket(bind, o, listener, error);
        };
        check(!listens({}, {"*"}) && !listens({"*"}, {}), "neither list may be empty");
        check(!listens({"*", "play.example"}, {"*"}) && !listens({"https://play.example"}, {"*"}) && !listens({"play.example:443"}, {"*"}), "a host is a name alone, and * stands alone");
        check(!listens({"*"}, {"play.example"}) && !listens({"*"}, {"https://play.example/"}), "an origin has its scheme and no path");
        check(!listens({"*.play.example"}, {"*"}) && !listens({"*"}, {"https://*.play.example"}), "a wildcard matches nothing, so it is refused");
        check(!listens({"sch\xc3\xb6n.example"}, {"*"}) && !listens({"*"}, {"https://sch\xc3\xb6n.example"}) && listens({"xn--schn-7qa.example"}, {"https://xn--schn-7qa.example"}), "a name outside ASCII is listed as a browser sends it");
        check(listens({"play.example"}, {"https://play.example", "http://127.0.0.1:8000"}) && listener.port != 0 && listener.certificate_sha256.size() == (webtransport ? 64u : 0u), "a listener with both opens");
    }
}

JAGE_TEST(web, a_desktop_client_joins_over_both) {
    std::string why;
    WebRig ws;
    check(ws.start(false, lists({"127.0.0.1"}, {"*"})), "the WebSocket listener starts");
    check(ws.join(ws.endpoint(false, "127.0.0.1"), why), "a client joins over ws://");
    // Bug: the client reported "the link refused it without naming why", the answer to its first request, which met a session that still opened.
    Player refused;
    check(!ws.enter(ws.endpoint(false, "localhost"), refused, why) && why.find("no WebSocket session with ws://localhost:") == 0, "a name the server does not list ends the session");
    check(ws.run(&refused, [&] { return refused.client->state() == ClientState::Disconnected; }) && connect_attempt_text(refused.client->connect_attempt()).contains(why), "and the client's own report says so");
    // the same when the session has ended before the client's first request
    web::WebEndpoint endpoint;
    check(web::parse_web_endpoint(ws.endpoint(false, "localhost"), endpoint, why), "the endpoint reads back");
    Player late;
    late.link = web::open_web_link(endpoint, jage::test::kNetworkBudgetMs, why);
    std::array<std::uint8_t, kMaxDatagram> in{};
    Address from;
    check(ws.run(nullptr, [&] { return late.link->receive(from, in) < 0; }), "its session ends");
    late.client = std::make_unique<Client>(*late.link);
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    const Address named = Address::local(1);
    TokenRequest r;
    r.client_id = 8;
    r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
    r.servers = std::span<const Address>(&named, 1);
    check(issue_connect_token(ws.key, r, token) && late.client->connect(token, platform::monotonic_ns(), endpoint.server_address()), "a client starts on it");
    check(ws.run(&late, [&] { return late.client->state() == ClientState::Disconnected; }) && late.client->connect_attempt().cause() == ConnectAttempt::Cause::LocalSend &&
              connect_attempt_text(late.client->connect_attempt()).contains("no WebSocket session with ws://localhost:"), "and names the reason too");
    WebRig wt;
    check(wt.start(true, lists({"localhost"}, {"https://play.example"})), "the WebTransport listener starts");
    check(wt.join(wt.endpoint(true, "localhost"), why), "a client that names no origin joins over https:// with the pin");
    check(!wt.join(wt.endpoint(true, "127.0.0.1"), why) && why.find("421") != std::string::npos, "an address that is not listed is a 421 at the session's request");
    const std::string foreign = wt.endpoint(true, "localhost");
    check(!wt.join(foreign.substr(0, foreign.find('#')), why) && why.find("#sha-256=") != std::string::npos, "without a pin a desktop client says what is missing");
}

// A player's host keeps his guests over both kinds of session while his main thread stands, and a desktop client over WebSocket keeps its place while its own does.
JAGE_TEST(web, a_session_outlives_an_end_that_stands) {
    for (const bool webtransport : {false, true}) {
        WebRig host;
        host.transport.any_thread = true;
        host.timeout_seconds = 10;
        const std::string name = webtransport ? "localhost" : "127.0.0.1", over = webtransport ? " over WebTransport" : " over WebSocket";
        check(host.start(webtransport, lists({name}, {"*"})) && host.server->any_thread_link(), "a listener the thread serves" + over);
        Player guest;
        std::string why;
        check(host.enter(host.endpoint(webtransport, name), guest, why), "a guest joins" + over + ": " + why);
        check(guest.link->any_thread() == !webtransport, "only a WebSocket client has a thread beside its owner's");
        if (guest.client->state() != ClientState::Connected) return;
        {
            const KeepAlive keep(*host.server);
            check(jage::test::hears(20, host.player_ahead, [&] { return guest.client->connection_stats().packets_received; }, [&] { host.play(guest); }), "the host's thread speaks on" + over);
            check(guest.client->state() == ClientState::Connected && host.server->client_count() == 1 && guest.client->server_stood_ns() > 10'000 * kMs, "the host stands and the guest stays and knows it" + over);
            check(host.run(&guest, [&] { return guest.client->server_stood_ns() < 0; }) && guest.client->state() == ClientState::Connected, "the host is back" + over);
        }
        if (webtransport) continue;
        const KeepAlive keep(*guest.client);
        check(jage::test::hears(20, host.server_ahead, [&] { return host.server->connection_stats(0).packets_received; }, [&] { host.serve(); }), "the guest's thread speaks on" + over);
        check(host.server->client_count() == 1, "the guest stands and keeps its place" + over);
        check(host.run(&guest, [&] { return host.server->client_stood_ns(0) < 0; }) && guest.client->state() == ClientState::Connected, "the guest is back" + over);
    }
}

JAGE_TEST(web, a_list_holds_what_a_browser_sends) {
    WebRig ws;
    check(ws.start(false, lists({"Play.Example.", "0:0:0:0:0:0:0:1"}, {"HTTPS://Play.Example:443"})), "the listener starts");
    std::vector<platform::TcpStream> held;
    check(status_of(ws.listener.port, "Host: play.example\r\nOrigin: https://play.example\r\n", held) == "101", "capitals, the root's dot and the scheme's own port make no other name");
    check(status_of(ws.listener.port, "Host: [::1]:7801\r\nOrigin: https://play.example\r\n", held) == "101", "nor does the long form of an address");
    check(status_of(ws.listener.port, "Host: play.example\r\nOrigin: https://play.example:8443\r\n", held) == "403", "another port is another origin");
}

JAGE_TEST(web, a_source_is_one_address_or_one_network) {
    Address a, b;
    const auto source = [](std::string_view header, Address& out) {
        const bool read = web::forwarded_address(header, out);
        out = web::source_of(out);
        return read;
    };
    check(source("198.51.100.9, 203.0.113.7", a) && a == Address::ipv4(203, 0, 113, 7, 0), "the last entry, which the nearest proxy wrote");
    check(source(" 203.0.113.7:4711 ", b) && a == b && source("::ffff:203.0.113.7", b) && a == b, "with a port or mapped into IPv6 it is the same one");
    check(source("[2001:db8:1:2::9]:443", a) && source("2001:db8:1:2:ffff::1", b) && a == b, "an IPv6 network of 64 bits is one source");
    check(source("2001:db8:1:3::9", b) && !(a == b), "another network is another one");
    check(web::forwarded_address("203.0.113.7:4711", a) && to_string(a) == "203.0.113.7:4711" && web::forwarded_address("[2001:db8:1:2::9]:443", a) && to_string(a) == "[2001:db8:1:2::9]:443", "the address itself keeps its port and all its bits");
    for (const char* bad : {"", "unknown", "localhost", "203.0.113", "[2001:db8::1", "203.0.113.7,"}) check(!web::forwarded_address(bad, a), bad);
}

// A session without a joined client ends by the listener's deadline, whatever it sends; a joined one stays until the server lets its client go.
JAGE_TEST(web, a_session_lasts_as_long_as_its_client) {
    for (const bool webtransport : {false, true}) {
        const std::string kind = webtransport ? "WebTransport: " : "WebSocket: ";
        web::WebListenerOptions o = lists({"localhost"}, {"*"});
        o.join_timeout_ms = 2000;
        WebRig rig;
        check(rig.start(webtransport, o), kind + "the listener starts");
        const std::string text = rig.endpoint(webtransport, "localhost");
        std::string why;
        Player player;
        check(rig.enter(text, player, why), kind + "a client joins");
        web::WebEndpoint endpoint;
        check(web::parse_web_endpoint(text, endpoint, why), "the endpoint reads back");
        const std::unique_ptr<web::WebLink> silent = web::open_web_link(endpoint, jage::test::kNetworkBudgetMs, why);
        const std::array<std::uint8_t, 16> noise{};
        std::array<std::uint8_t, kMaxDatagram> in{};
        Address from;
        bool opened = false;
        const bool ended = rig.run(&player, [&] {
            (void)silent->send(endpoint.server_address(), noise);
            (void)silent->receive(from, in);
            opened = opened || silent->state() == web::WebLink::State::Open;
            return silent->state() == web::WebLink::State::Closed;
        });
        check(opened && ended, kind + "a session that sends and never joins is closed");
        check(player.client->state() == ClientState::Connected && player.link->state() == web::WebLink::State::Open, kind + "the joined one outlives the deadline");
        rig.server->disconnect(0, 7);
        check(rig.run(&player, [&] {
            if (player.client->state() != ClientState::Connected) (void)player.link->receive(from, in);
            // a WebSocket link is closed by its own thread, before the client's next step reads the goodbye
            return player.link->state() == web::WebLink::State::Closed && player.client->state() != ClientState::Connected;
        }), kind + "a client the server let go reads its goodbye and loses its session");
    }
}

// A page's session has a number for an address: what a game logs or blocks by is the machine at the other end.
JAGE_TEST(web, the_server_knows_the_machine_a_page_plays_on) {
    for (const bool webtransport : {false, true}) {
        const std::string kind = webtransport ? "WebTransport: " : "WebSocket: ";
        WebRig rig;
        check(rig.start(webtransport, lists({"localhost"}, {"*"})), kind + "the listener starts");
        Player player;
        std::string why;
        check(rig.enter(rig.endpoint(webtransport, "localhost"), player, why), kind + "a client joins");
        const Address machine = rig.server->client_remote(0);
        check(rig.server->client_address(0).kind == Address::Kind::Local && web::source_of(machine) == Address::ipv4(127, 0, 0, 1, 0) && machine.port != 0, kind + to_string(machine));
    }
    WebRig rig;
    check(rig.start(false, lists({"*"}, {"*"})), "a listener behind a proxy starts");
    std::vector<platform::TcpStream> held;
    check(status_of(rig.listener.port, "Host: play.example\r\nX-Forwarded-For: 198.51.100.9, 2001:db8:1:2::9\r\n", held) == "101", "the proxy names its player");
    const Address session = Address::local(1, kWebSocketPortMarker);
    (void)rig.run(nullptr, [&] { return !(rig.listener.link->remote(session) == session); });
    check(to_string(rig.listener.link->remote(session)) == "[2001:db8:1:2::9]:0", to_string(rig.listener.link->remote(session)));
}

// QUIC, TLS and HTTP/3 run on the listener's own thread: a page's session opens while the game's thread does something else.
JAGE_TEST(web, a_webtransport_session_opens_without_the_games_thread) {
    WebRig rig;
    check(rig.start(true, lists({"localhost"}, {"*"})), "the listener starts");
    web::WebEndpoint endpoint;
    std::string why;
    check(web::parse_web_endpoint(rig.endpoint(true, "localhost"), endpoint, why), "its endpoint reads back");
    const std::unique_ptr<web::WebLink> link = web::open_web_link(endpoint, 10'000, why);
    std::array<std::uint8_t, kMaxDatagram> in{};
    Address from;
    const jage::test::HangDeadline deadline;
    while (link->state() == web::WebLink::State::Opening && deadline.open()) {
        (void)link->receive(from, in);
        platform::sleep_ns(200'000);
    }
    check(link->state() == web::WebLink::State::Open, "no update of the server came between: " + link->failure());
}

JAGE_TEST(web, one_address_cannot_take_every_session) {
    WebRig ws;
    check(ws.start(false, lists({"*"}, {"*"})), "the WebSocket listener starts");
    std::vector<platform::TcpStream> held;
    const auto from = [&](std::string_view forwarded) { return status_of(ws.listener.port, "Host: play.example\r\nX-Forwarded-For: " + std::string(forwarded) + "\r\n", held); };
    int taken = 0;
    while (taken < 64 && from("10.0.0." + std::to_string(taken) + ", 203.0.113.7") == "101") ++taken;
    check(taken == 32, "one address behind the proxy holds 32 sessions without a client");
    check(from("203.0.113.8") == "101" && status_of(ws.listener.port, "Host: play.example\r\n", held) == "101", "another address, and one the proxy does not name, still enter");

    WebRig wt;
    check(wt.start(true, lists({"localhost"}, {"*"})), "the WebTransport listener starts");
    web::WebEndpoint endpoint;
    std::string why;
    check(web::parse_web_endpoint(wt.endpoint(true, "localhost"), endpoint, why), "its endpoint reads back");
    std::vector<std::unique_ptr<web::WebLink>> links;
    std::array<std::uint8_t, kMaxDatagram> in{};
    Address peer;
    int open = 0;
    for (bool entered = true; entered && open < 64; open += entered ? 1 : 0) {
        links.push_back(web::open_web_link(endpoint, jage::test::kNetworkBudgetMs, why));
        (void)wt.run(nullptr, [&] {
            for (auto& link : links) (void)link->receive(peer, in);
            return links.back()->state() != web::WebLink::State::Opening;
        });
        entered = links.back()->state() == web::WebLink::State::Open;
    }
    check(open == 32, "one address holds 32 WebTransport sessions without a client");
}

// A full listener stays open to a new player: the oldest session without a joined client gives up its place, a joined one never does.
JAGE_TEST(web, a_full_listener_closes_the_oldest_waiting_session_for_a_new_one) {
    constexpr std::uint32_t kPlaces = 3;
    for (const bool webtransport : {false, true}) {
        const std::string kind = webtransport ? "WebTransport: " : "WebSocket: ";
        WebSocketServerLink sockets;
        QuicServer quic;
        std::string error, text;
        if (webtransport) {
            QuicServerConfig qc;
            qc.bind = Address::ipv4(127, 0, 0, 1, 0);
            check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), qc.identity) && quic.open(qc, error), kind + "the server binds: " + error);
            text = "https://localhost:" + std::to_string(quic.local_address().port) + "/jage#sha-256=";
            for (const std::uint8_t b : qc.identity.leaf_sha256()) text += {"0123456789abcdef"[b >> 4], "0123456789abcdef"[b & 15]};
        } else {
            WebSocketServerOptions o;
            o.max_sessions = kPlaces;
            o.join_timeout_ms = jage::test::kNetworkBudgetMs;
            check(sockets.listen("127.0.0.1", 0, o), kind + "the server listens");
            text = "ws://127.0.0.1:" + std::to_string(sockets.port()) + "/jage";
        }
        WebTransportServerConfig wc;
        wc.max_connections = wc.max_sessions = kPlaces;
        wc.join_timeout_ns = jage::test::kNetworkBudgetNs;
        WebTransportServerLink sessions(quic, wc);
        Link& server = webtransport ? static_cast<Link&>(sessions) : static_cast<Link&>(sockets);
        web::WebEndpoint endpoint;
        check(web::parse_web_endpoint(text, endpoint, error), kind + "the endpoint reads back");
        std::vector<std::unique_ptr<web::WebLink>> links;
        std::array<std::uint8_t, kMaxDatagram> in{};
        Address peer;
        const auto run = [&](const auto& done) {
            const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
            while (!done() && platform::monotonic_ns() < end) platform::sleep_ns(200'000);
        };
        const auto state = [&](std::size_t i) { return links[i]->state(); };
        // the server's address of the session a new link opened, invalid for one that was refused
        const auto enter = [&] {
            links.push_back(web::open_web_link(endpoint, jage::test::kNetworkBudgetMs, error));
            const std::array<std::uint8_t, 1> name = {static_cast<std::uint8_t>(links.size())};
            Address entered;
            run([&] {
                for (auto& link : links) (void)link->receive(peer, in);
                (void)links.back()->send(endpoint.server_address(), name);
                while (server.receive(peer, in) > 0)
                    if (in[0] == name[0]) entered = peer;
                return entered.valid() || links.back()->state() == web::WebLink::State::Closed;
            });
            return entered;
        };
        const auto closes = [&](std::size_t i) {
            run([&] {
                (void)server.receive(peer, in);
                (void)links[i]->receive(peer, in);
                return links[i]->state() == web::WebLink::State::Closed;
            });
            return state(i) == web::WebLink::State::Closed;
        };
        server.joined(enter());
        check(enter().valid() && enter().valid(), kind + "one joined and two waiting sessions fill the listener");
        const Address fourth = enter();
        check(fourth.valid() && closes(1) && state(0) == web::WebLink::State::Open && state(2) == web::WebLink::State::Open, kind + "a fourth takes the place of the oldest waiting one");
        const Address fifth = enter();
        check(fifth.valid() && closes(2) && state(0) == web::WebLink::State::Open && state(3) == web::WebLink::State::Open, kind + "a fifth that of the next");
        server.joined(fourth);
        server.joined(fifth);
        check(!enter().valid() && state(0) == web::WebLink::State::Open && state(3) == web::WebLink::State::Open && state(4) == web::WebLink::State::Open, kind + "with every client joined a sixth is refused");
        check((webtransport ? sessions.stats().gave_way : sockets.stats().gave_way) == 2, kind + "two sessions gave way");
    }
}

JAGE_TEST(web, a_proxy_that_names_no_player_is_logged_once) {
    struct Heard {
        std::atomic<int> warnings{0};
        static void hear(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Warning && std::string_view(d.message).find("X-Forwarded-For") != std::string_view::npos) ++static_cast<Heard*>(user)->warnings;
        }
    } heard;
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    WebRig rig;
    check(rig.start(false, lists({"*"}, {"*"})), "the listener starts");
    std::vector<platform::TcpStream> held;
    jage::core::replace_diagnostic_sink(&Heard::hear, &heard);
    check(status_of(rig.listener.port, "Host: play.example\r\nX-Forwarded-For: 203.0.113.7\r\n", held) == "101", "a named player enters");
    const int named = heard.warnings;
    check(status_of(rig.listener.port, "Host: play.example\r\n", held) == "101" && status_of(rig.listener.port, "Host: play.example\r\n", held) == "101", "so do two the proxy does not name");
    jage::core::replace_diagnostic_sink(before, user);
    check(named == 0 && heard.warnings == 1, "one Warning says that the header is missing");
}

// Streams are no part of the game's session: a page that opens some gets each one reset, and the server never holds their data.
JAGE_TEST(web, a_webtransport_session_carries_no_streams) {
    WebRig rig;
    check(rig.start(true, lists({"localhost"}, {"*"})), "the listener starts");
    web::WebEndpoint endpoint;
    std::string error;
    check(web::parse_web_endpoint(rig.endpoint(true, "localhost"), endpoint, error), "its endpoint reads back");
    QuicClientConfig qc;
    qc.server_name = "localhost";
    qc.certificate_hashes = endpoint.certificate_hashes;
    qc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
    const std::unique_ptr<QuicConnection> quic = quic_connect(Address::ipv4(127, 0, 0, 1, rig.listener.port), qc, platform::monotonic_ns(), error);
    check(quic != nullptr, "a QUIC client starts: " + error);
    if (quic == nullptr) return;
    WebTransportClientConfig wc;
    wc.max_streams = 64;
    wc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
    WebTransportClientLink link(*quic, wc);
    std::array<std::uint8_t, kMaxDatagram> in{};
    Address from;
    check(rig.run(nullptr, [&] { (void)link.receive(from, in); return link.state() == WebTransportState::Open; }), "the session opens");
    std::vector<QuicStreamId> streams;
    const std::vector<std::uint8_t> bulk(4096, std::uint8_t{1});
    for (QuicStreamId id = 0; streams.size() < 64 && link.open_stream(true, id); streams.push_back(id)) (void)link.write_stream(id, bulk, false);
    check(!streams.empty() && streams.size() < 8, "HTTP/3's own streams are all a client may open");
    check(rig.run(nullptr, [&] {
        (void)link.receive(from, in);
        return std::all_of(streams.begin(), streams.end(), [&](QuicStreamId id) { return link.read_stream(id, in).reset; });
    }), "and the server resets each");
    check(link.state() == WebTransportState::Open, "the session stays");
}

// A TLS server name outside the list ends the handshake before a certificate is sent.
JAGE_TEST(web, the_tls_server_name_is_checked) {
    QuicServerConfig sc;
    sc.bind = Address::ipv4(127, 0, 0, 1, 0);
    sc.server_names = {"play.example"};
    check(make_self_signed_identity("play.example", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), sc.identity), "a certificate");
    QuicServer server;
    std::string error;
    check(server.open(sc, error), "the server binds");
    const auto handshake = [&](std::string_view name) {
        QuicClientConfig cc;
        cc.server_name = std::string(name);
        cc.certificate_hashes = {sc.identity.leaf_sha256()};
        cc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
        const std::unique_ptr<QuicConnection> c = quic_connect(server.local_address(), cc, platform::monotonic_ns(), error);
        const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
        while (c && !c->established() && !c->closed() && platform::monotonic_ns() < end) {
            c->poll(platform::monotonic_ns());
            server.poll(platform::monotonic_ns());
            platform::sleep_ns(200'000);
        }
        return c && c->established();
    };
    check(handshake("play.example"), "the listed name completes the handshake");
    check(!handshake("evil.example"), "another name does not");
}
