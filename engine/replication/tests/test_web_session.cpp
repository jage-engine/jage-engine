#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "jage/net/link.hpp"
#include "jage/net/token.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

using namespace jage::replication;
using jage::test::check;
namespace net = jage::net;
namespace platform = jage::platform;

namespace {

std::array<std::uint8_t, net::kConnectTokenBytes> ticket(const net::Address& server, std::uint64_t client_id) {
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    net::TokenRequest r;
    r.client_id = client_id;
    r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
    r.expire_seconds = r.timeout_seconds = jage::test::kNetworkBudgetSeconds;
    r.servers = std::span<const net::Address>(&server, 1);
    r.key_id = kLocalKeyId;
    check(net::issue_connect_token(local_token_key(), r, token), "a ticket is issued");
    return token;
}

}  // namespace

// One server on UDP, WebSocket and WebTransport: a client over each holds the server's resting sea, bit for bit as the wire carries it.
JAGE_TEST(web, one_world_over_udp_websocket_and_webtransport) {
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "port";
    so.web.websocket = so.web.webtransport = std::uint16_t{0};
    so.web.options.hosts = {"localhost", "127.0.0.1"};
    so.web.options.origins = {"*"};
    Session server(so);
    SeaRules rules;
    rules.npcs = 8;
    rules.stop_at = 4 * 30;
    install_sea(server, rules);
    std::string error;
    const net::Address bind = net::Address::ipv4(127, 0, 0, 1, 0);
    check(server.listen_udp(bind, error) && server.listen_web(bind, error), "the server listens three ways");
    const std::vector<std::string> pages = server.web_endpoints();
    check(pages.size() == 2 && pages[0].starts_with("ws://localhost:") && pages[1].starts_with("https://localhost:") && pages[1].find("#sha-256=") != std::string::npos, "and names both web endpoints, the pin included");
    if (pages.size() != 2) return;

    std::vector<std::unique_ptr<Session>> clients;
    for (int i = 0; i < 3; ++i) {
        SessionOptions co;
        co.role = NetRole::Client;
        co.name = i == 0 ? "udp" : i == 1 ? "websocket" : "webtransport";
        clients.push_back(std::make_unique<Session>(co));
        install_sea(*clients.back(), rules);
        const auto token = ticket(server.listen_address(), 100 + static_cast<std::uint64_t>(i));
        check(i == 0 ? clients.back()->connect_udp(token, error) : clients.back()->connect_web(pages[static_cast<std::size_t>(i) - 1], token, error), co.name + " starts its connect");
    }
    SeaDigest at_server;
    const auto agree = [&] {
        at_server = sea_digest(server);
        return at_server.ghosts == rules.npcs + 3 && server.server()->tick().value > rules.stop_at + 30 * 3 && std::all_of(clients.begin(), clients.end(), [&](const auto& c) {
            const SeaDigest d = sea_digest(*c);
            return c->client()->synchronised() && d.hash == at_server.hash && d.ghosts == at_server.ghosts && d.predicted_close;
        });
    };
    const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    bool same = false;
    for (int frame = 0; platform::monotonic_ns() < end && !same; ++frame) {
        server.update();
        for (auto& c : clients) c->update();
        platform::sleep_ns(1'000'000);
        if (frame % 50 == 0) same = agree();
    }
    check(same, "server and clients hold one state");
    for (auto& c : clients) {
        std::string why;
        check(sea_matches(server, *c, why), c->name() + ": " + why);
    }
    // the digest is no constant: one NPC moved by a grid step changes it
    jage::ecs::Query npcs(server.world(), jage::ecs::QueryDesc{{jage::ecs::type_id<SeaNpc>(), jage::ecs::type_id<NetGhost>()}, {jage::ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    npcs.each_chunk([](jage::ecs::ChunkView& v) { if (v.count != 0) v.get<SeaNpc>()[0].heading += 1; });
    check(sea_digest(server).hash != at_server.hash, "a changed ship is another number");

    const auto next = ticket(server.listen_address(), 200);
    check(!clients[1]->switch_server(next, error) && error.find("web session") != std::string::npos, "a web session does not switch servers with a UDP ticket");
}

// A client over each kind of web session moves to the next server's web endpoint on the same connection, and a refused switch moves nothing.
JAGE_TEST(web, a_web_client_switches_to_the_next_servers_web_endpoint) {
    SeaRules rules;
    rules.npcs = 4;
    std::string error;
    std::vector<std::unique_ptr<Session>> servers, clients;
    for (const char* name : {"first", "second"}) {
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = name;
        so.web.websocket = so.web.webtransport = std::uint16_t{0};
        so.web.options.hosts = {"localhost", "127.0.0.1"};
        so.web.options.origins = {"*"};
        servers.push_back(std::make_unique<Session>(so));
        install_sea(*servers.back(), rules);
        check(servers.back()->listen(net::Address::ipv4(127, 0, 0, 1, 0), error) && servers.back()->web_endpoints().size() == 2, "a server listens: " + error);
    }
    Session &first = *servers[0], &second = *servers[1];
    if (second.web_endpoints().size() != 2) return;
    for (std::size_t i = 0; i < 2; ++i) {
        SessionOptions co;
        co.role = NetRole::Client;
        co.name = i == 0 ? "websocket" : "webtransport";
        clients.push_back(std::make_unique<Session>(co));
        install_sea(*clients.back(), rules);
        check(clients.back()->connect_web(first.web_endpoints()[i], ticket(first.listen_address(), 400 + i), error), co.name + " starts its connect: " + error);
    }
    const auto stand_ins = [](Session& c) {
        jage::ecs::Query q(c.world(), jage::ecs::QueryDesc{{jage::ecs::type_id<NetStandIn>()}, {}, {}, {}, false});
        return q.entity_count();
    };
    const auto plays_on = [&](Session& server) {
        return server.transport_server()->client_count() == 2 && std::ranges::all_of(clients, [&](const auto& c) {
            return c->client()->synchronised() && stand_ins(*c) == 0 && sea_digest(*c).ghosts == rules.npcs + 2;
        });
    };
    const auto run_until = [&](Session& server) {
        for (const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; platform::monotonic_ns() < end && !plays_on(server);) {
            for (auto& s : servers) s->update();
            for (auto& c : clients) c->update();
            platform::sleep_ns(1'000'000);
        }
        return plays_on(server);
    };
    check(run_until(first), "both play on the first server");
    for (std::size_t i = 0; i < 2; ++i) {
        Session& c = *clients[i];
        const jage::ecs::Entity connection = c.client()->connection();
        const auto token = ticket(second.listen_address(), 500 + i);
        check(!c.switch_server("https://", token, error) && !error.empty() && !c.switch_server("udp://127.0.0.1:1", token, error) && error.find("web session") != std::string::npos,
              c.name() + ": an endpoint that reads as none, and one that is no web endpoint, are refused");
        check(c.transport_client()->state() == net::ClientState::Connected && stand_ins(c) == 0, c.name() + " plays on where it was");
        check(c.switch_server(second.web_endpoints()[i], token, error), c.name() + " switches: " + error);
        check(c.client()->connection() == connection && stand_ins(c) == 1, c.name() + " keeps its connection, and its ship stands in");
    }
    check(run_until(second), "both play on the second server");
    for (const auto& c : clients) check(c->client()->stats().switches == 1 && jage::net::is_web_address(c->transport_client()->server_address()), c->name() + " switched once, web session to web session");
}

// A game's own switch: the call takes the next server's web endpoint behind the token, as the handover event carries both.
JAGE_TEST(web, a_games_switch_takes_the_web_endpoint_behind_the_token) {
    std::string error;
    SeaRules rules;
    rules.npcs = 2;
    std::vector<std::unique_ptr<Session>> servers;
    for (const char* name : {"first", "second"}) {
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = name;
        so.web.websocket = std::uint16_t{0};
        so.web.options.hosts = {"localhost", "127.0.0.1"};
        so.web.options.origins = {"*"};
        servers.push_back(std::make_unique<Session>(so));
        install_sea(*servers.back(), rules);
        check(servers.back()->listen(net::Address::ipv4(127, 0, 0, 1, 0), error) && servers.back()->web_endpoints().size() == 1, "a server listens: " + error);
    }
    const JageApi& api = jage::scripting::api();
    JageSim* sim = api.net_world_create(2, "web.game", 8, 30);
    JageWorld* world = sim != nullptr ? api.sim_world(sim) : nullptr;
    Session* client = world != nullptr ? session_of(jage::scripting::world_of(world)) : nullptr;
    check(client != nullptr, "the game has a client world");
    if (client == nullptr || servers[1]->web_endpoints().size() != 1) return;
    install_sea(*client, rules);
    const auto plays_on = [&](Session& server) {
        for (const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; platform::monotonic_ns() < end;) {
            for (auto& s : servers) s->update();
            client->update();
            if (server.transport_server()->client_count() == 1 && client->client()->synchronised()) return true;
            platform::sleep_ns(1'000'000);
        }
        return false;
    };
    check(client->connect_web(servers[0]->web_endpoints()[0], ticket(servers[0]->listen_address(), 410), error) && plays_on(*servers[0]), "it plays on the first server: " + error);
    const auto token = ticket(servers[1]->listen_address(), 411);
    std::vector<std::uint8_t> both(token.begin(), token.end());
    const auto go = [&](std::size_t length) { return api.net_switch_server_from(world, both.data(), static_cast<std::uint32_t>(length), 0); };
    check(go(token.size()) == 0 && go(token.size() - 1) == 0 && client->transport_client()->state() == net::ClientState::Connected, "the token alone, and a part of one, lead a page nowhere");
    for (const char c : servers[1]->web_endpoints()[0]) both.push_back(static_cast<std::uint8_t>(c));
    check(go(both.size()) == 1 && plays_on(*servers[1]) && net::is_web_address(client->transport_client()->server_address()), "the endpoint behind it leads to the second server");
    api.net_world_destroy(sim);
}

// A client that joined the server of its own process over WebSocket stands with it: a thread that spoke for the client alone would count the
// server's silence.
JAGE_TEST(web, a_client_stands_with_the_server_of_its_own_process) {
    for (const bool here : {true, false}) {
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = "own";
        so.web.websocket = std::uint16_t{0};
        so.web.options.hosts = {"*"};
        so.web.options.origins = {"*"};
        auto made = std::make_unique<Session>(so);
        Session& server = *made;
        std::string error;
        check(server.listen(net::Address::ipv4(127, 0, 0, 1, 0), error) && server.web_endpoints().size() == 1, "the server listens: " + error);
        const std::uint64_t id = here ? register_session(std::move(made)) : 0;  // a server in no registry is another process to the client
        SessionOptions co;
        co.role = NetRole::Client;
        Session client(co);
        check(client.connect_web(server.web_endpoints().front(), ticket(server.listen_address(), 300), error), "the client connects: " + error);
        check(client.keeps_alive() == !here, here ? "no thread speaks for it" : "a client of another process has its thread");
        if (here) check(destroy_session(id), "the server ends");
    }
}

JAGE_TEST(web, a_refused_endpoint_or_list_says_why) {
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "closed";
    so.web.websocket = std::uint16_t{0};
    Session server(so);
    std::string error;
    check(!server.listen_web(net::Address::ipv4(127, 0, 0, 1, 0), error) && error.find("*") != std::string::npos, "a listener without hosts and origins does not open");
    so.web.webtransport = std::uint16_t{0};
    so.web.options.hosts = {"*"};
    so.web.options.origins = {"*"};
    so.web.options.certificate = "no-such-chain.pem";
    so.web.options.certificate_key = "no-such-key.pem";
    Session half(so);
    check(!half.listen_web(net::Address::ipv4(127, 0, 0, 1, 0), error) && half.web_endpoints().empty(), "both web listeners open or neither");
    SessionOptions co;
    co.role = NetRole::Client;
    co.name = "client";
    Session client(co);
    const auto token = ticket(net::Address::ipv4(127, 0, 0, 1, 7777), 1);
    check(!client.connect_web("https://127.0.0.1:1", token, error) && error.find("#sha-256=") != std::string::npos, "a desktop client asks for the pin");
    check(!client.connect_web("udp://127.0.0.1:1", token, error), "a UDP endpoint is no web endpoint");
}

// Every port opens before the first one serves, and a refused one leaves none open.
JAGE_TEST(web, a_refused_port_leaves_none_open) {
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "port";
    so.web.options.hosts = {"*"};
    so.web.options.origins = {"*"};
    platform::TcpListener probe;
    check(probe.listen("127.0.0.1", 0), "a free TCP port is found");
    const std::uint16_t tcp = probe.port();
    probe.close();
    so.web.websocket = tcp;
    net::UdpLink taken;
    check(taken.open(net::Address::ipv4(127, 0, 0, 1, 0)), "a UDP port is taken");
    std::string error;
    Session late(so);
    check(!late.listen(taken.local_address(), error) && error.starts_with("cannot bind UDP") && late.web_endpoints().empty(), "a taken UDP port refuses the server");
    platform::TcpStream page;
    check(!page.connect("127.0.0.1", tcp, 500), "and leaves no WebSocket port open");

    const net::Address free_again = taken.local_address();
    taken.socket().close();
    so.web.options.certificate = "no-such-chain.pem";
    so.web.options.certificate_key = "no-such-key.pem";
    so.web.webtransport = std::uint16_t{0};
    Session unsigned_server(so);
    check(!unsigned_server.listen(free_again, error) && unsigned_server.listen_address() == net::Address{}, "a missing certificate refuses the server");
    check(taken.open(free_again), "and leaves the UDP port free");
}

// The port without TLS is for a proxy on this machine unless the host names another interface; 127.0.0.2 reaches a port of every interface, on macOS it is no address.
JAGE_TEST(web, the_websocket_port_stays_on_this_machine) {
    for (const bool open : {false, true}) {
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = "port";
        so.web.websocket = std::uint16_t{0};
        so.web.options.hosts = {"*"};
        so.web.options.origins = {"*"};
        if (open) so.web.websocket_bind = "0.0.0.0";
        Session server(so);
        std::string error;
        check(server.listen(net::Address::ipv4(0, 0, 0, 0, 0), error), "the server listens");
        const std::string endpoint = server.web_endpoints().empty() ? std::string("ws://127.0.0.1:1/jage") : server.web_endpoints().front();
        jage::net::WebEndpoint page;
        check(jage::net::parse_web_endpoint(endpoint, page, error), "its endpoint reads back");
        platform::TcpStream proxy, page_of_the_lan;
        check(proxy.connect("127.0.0.1", page.port, jage::test::kNetworkBudgetMs), "a proxy on this machine reaches the port");
#if !defined(__APPLE__)
        check(page_of_the_lan.connect("127.0.0.2", page.port, 500) == open, "another interface is served only when the host names it");
#endif
    }
}
