#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include "net_fixture.hpp"
#include "jage/net/web_link.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;

namespace web = jage::net;

namespace {

using Ticket = std::array<std::uint8_t, kConnectTokenBytes>;

// A token as an account service seals it: its own client id, the player's account and character.
Ticket ticket(const Key& key, std::uint64_t client_id, std::uint64_t account, std::uint64_t character, std::uint64_t unix_time, std::uint32_t timeout_seconds = kSilenceSeconds) {
    const Address server = Address::local(1);
    TokenRequest r;
    r.client_id = client_id;
    r.now_unix = unix_time;
    r.timeout_seconds = timeout_seconds;
    r.servers = std::span<const Address>(&server, 1);
    write_claims({account, character}, r.user_data);
    Ticket t{};
    check(issue_connect_token(key, r, t), "the token is sealed");
    return t;
}

struct Guest {
    LoopbackLink link;
    Client client;
    Guest(World& w, std::uint32_t address) : link(w.hub, address), client(link, w.config) {}
    void ask(World& w, std::uint64_t client_id, std::uint64_t account, std::uint64_t character) { check(client.connect(ticket(w.key, client_id, account, character, g_unix), w.now), "a handshake starts"); }
    [[nodiscard]] bool over() const { return client.state() == ClientState::Connected || client.state() == ClientState::Disconnected; }
    // whether the login got in
    bool join(World& w, std::uint64_t client_id, std::uint64_t account, std::uint64_t character) {
        ask(w, client_id, account, character);
        for (int i = 0; i < 400 && !over(); ++i) w.step(kMs, client);
        return client.state() == ClientState::Connected;
    }
    [[nodiscard]] bool denied() const { return client.state() == ClientState::Disconnected && client.last_reason() == DisconnectReason::Denied; }
};

// The server's slot of the connection with this client id, -1 for none.
std::int64_t slot_of(const Server& s, std::uint64_t client_id) {
    for (ClientIndex i = 0; i < s.max_clients(); ++i)
        if (s.connected(i) && s.client_id(i) == client_id) return i;
    return -1;
}

}  // namespace

// A place kept for an arrival that will not come is free at once, for the next login; only its own account gives it back.
JAGE_TEST(places, a_released_place_goes_to_the_next_login) {
    World w(2);
    Guest resident(w, 100), early(w, 101), next(w, 102), late(w, 103);
    check(resident.join(w, 1, 10, 40), "one place is taken");
    check(w.server->reserve_handover(12, 45, false) && !w.server->handover_room(false), "the other is kept for an arrival");
    check(!early.join(w, 2, 13, 46) && early.denied(), "a login finds the server full");
    check(!w.server->release_handover(13, 45) && !w.server->release_handover(12, 46) && !w.server->handover_room(false), "another account or character gives nothing back");
    check(w.server->release_handover(12, 45) && w.server->handover_room(false), "given back, the place is free");
    check(!w.server->release_handover(12, 45), "once");
    check(next.join(w, 3, 13, 46) && w.server->client_count() == 2, "the next login has it");
    check(!late.join(w, 4, 12, 45) && late.denied(), "the arrival has none any more");
}

// A player who comes back takes their own place in a full server, while their older connection still counts. Nobody else does.
JAGE_TEST(places, who_comes_back_takes_their_own_place) {
    World w(2);
    Guest lost(w, 100), resident(w, 101);
    check(lost.join(w, 1, 12, 45) && resident.join(w, 2, 20, 50), "two players fill the server");
    // from here on the first client is silent
    std::uint32_t address = 102;
    std::uint64_t id = 3;
    for (const auto& [account, character] : {std::pair<std::uint64_t, std::uint64_t>{13, 45}, {12, 46}, {13, 46}, {12, 0}, {0, 45}, {0, 0}}) {
        Guest other(w, address++);
        check(!other.join(w, id++, account, character) && other.denied(), "account " + std::to_string(account) + " with character " + std::to_string(character) + " has no place here");
    }
    Guest back(w, address++), third(w, address++), fourth(w, address++);
    check(back.join(w, 20, 12, 45), "the player is back");
    check(slot_of(*w.server, 1) >= 0 && w.server->client_count() == 3 && w.server->login_limit() == 2, "the older connection is the owner's to end");
    check(!third.join(w, 21, 12, 45) && third.denied(), "no third one gets in beside the two");
    w.server->disconnect(static_cast<ClientIndex>(slot_of(*w.server, 1)), 8);
    Event e;
    while (w.server->poll(e)) {}
    w.step(kMs, back.client, resident.client);
    check(w.server->client_count() == 2 && back.client.state() == ClientState::Connected && resident.client.state() == ClientState::Connected, "then there are as many as before");
    check(fourth.join(w, 22, 12, 45), "the next time it goes the same way");
}

// A returning character and its older connection count as one place, in a full server and in one with room, until one of the two ends.
JAGE_TEST(places, a_returning_character_and_its_older_connection_count_as_one_place) {
    World w(3);
    Guest lost(w, 100), back(w, 101), second(w, 102), third(w, 103), fourth(w, 104), fifth(w, 105), sixth(w, 106);
    const auto ends = [&](std::uint64_t client_id) {
        w.server->disconnect(static_cast<ClientIndex>(slot_of(*w.server, client_id)), 8);
        Event e;
        while (w.server->poll(e)) {}
    };
    check(lost.join(w, 1, 12, 45) && back.join(w, 2, 12, 45) && w.server->client_count() == 2, "a player comes back to a server with room");
    check(second.join(w, 3, 20, 50) && w.server->handover_room(false) && third.join(w, 4, 21, 51), "two more players have the two other places");
    check(w.server->client_count() == 4 && !w.server->handover_room(false) && !w.server->reserve_handover(22, 52, false), "then the server is full");
    check(!fourth.join(w, 5, 22, 52) && fourth.denied(), "for the next login as well");
    ends(1);
    check(w.server->client_count() == 3 && !w.server->handover_room(false), "the older connection ends, and the place is the player's");
    ends(3);
    check(fifth.join(w, 6, 23, 53) && !w.server->handover_room(false), "a place that gets free goes to one login");
    check(sixth.join(w, 7, 12, 45) && w.server->client_count() == 4, "the player comes back once more");
    ends(7);
    check(w.server->client_count() == 3 && !w.server->handover_room(false), "and the newer one ends: the place is still the player's");
    ends(2);
    check(w.server->handover_room(false), "both ended, the place is free");
}

// Of two logins of one player on their way at once, one gets in.
JAGE_TEST(places, two_logins_of_one_player_at_once_are_one_more) {
    World w(1);
    Guest lost(w, 100), left(w, 101), right(w, 102);
    check(lost.join(w, 1, 12, 45), "the only place is taken");
    left.ask(w, 2, 12, 45);
    right.ask(w, 3, 12, 45);
    for (int i = 0; i < 400 && !(left.over() && right.over()); ++i) w.step(kMs, left.client, right.client);
    check((left.client.state() == ClientState::Connected) != (right.client.state() == ClientState::Connected) && (left.denied() || right.denied()) && w.server->client_count() == 2, "one is in, the other was denied");
}

// The older connection ends while the player is on the way back, and somebody else takes the free place: the server stays at its limit.
JAGE_TEST(places, who_is_on_the_way_back_has_no_place_once_the_older_connection_is_gone) {
    World w(1);
    Guest lost(w, 100), back(w, 101), stranger(w, 102);
    check(lost.join(w, 1, 12, 45), "the only place is taken");
    back.ask(w, 2, 12, 45);
    w.step(kMs, back.client);  // its challenge is on the way
    w.server->disconnect(static_cast<ClientIndex>(slot_of(*w.server, 1)), 8);
    Event e;
    while (w.server->poll(e)) {}
    check(stranger.join(w, 3, 20, 50), "somebody else has the place");
    bool challenged = false;
    for (int i = 0; i < 400 && !back.over(); ++i) {
        w.step(kMs, back.client, stranger.client);
        challenged = challenged || back.client.state() == ClientState::SendingResponse;
    }
    check(challenged && back.denied() && w.server->client_count() == 1, "the server is full for the player, who had a challenge");
}

// Who comes back leaves a place that is reserved for somebody else alone.
JAGE_TEST(places, who_comes_back_takes_no_reserved_place) {
    World w(2);
    Guest lost(w, 100), back(w, 101), arrival(w, 102), stranger(w, 103);
    check(lost.join(w, 1, 12, 45) && w.server->reserve_handover(20, 50, false), "one place is taken, one reserved");
    check(back.join(w, 2, 12, 45), "the player is back");
    check(arrival.join(w, 3, 20, 50), "the arrival has the reserved place");
    check(!stranger.join(w, 4, 30, 60) && stranger.denied(), "a stranger finds the server full");
}

// The same over both kinds of web session: the listener lets the player's new session in, and a stranger reads that the server is full.
JAGE_TEST(web, a_player_in_a_browser_comes_back_to_a_full_server) {
    for (const bool webtransport : {false, true}) {
        const std::string kind = webtransport ? "WebTransport: " : "WebSocket: ";
        const auto unix_now = [] { return static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000); };
        web::WebListenerOptions options;
        options.max_clients = 1;
        options.hosts = {"localhost"};
        options.origins = {"*"};
        web::WebListener listener;
        std::string error;
        const Address bind = Address::ipv4(127, 0, 0, 1, 0);
        const bool listens = webtransport ? web::listen_webtransport(bind, options, listener, error) : web::listen_websocket(bind, options, listener, error);
        check(listens, kind + "the listener starts: " + error);
        if (!listens) return;
        ServerConfig sc;
        sc.token_keys = {{0, test_key(7)}};
        sc.public_addresses = {Address::local(1)};
        sc.max_clients = 1;
        sc.connects_per_second = 1000;
        Server server(std::move(sc));
        server.add_link(*listener.link);
        web::WebEndpoint endpoint;
        const std::string text = std::string(webtransport ? "https://localhost:" : "ws://localhost:") + std::to_string(listener.port) + "/jage" + (webtransport ? "#sha-256=" + listener.certificate_sha256 : "");
        check(web::parse_web_endpoint(text, endpoint, error), kind + "its endpoint reads back: " + error);
        struct Page {
            std::unique_ptr<web::WebLink> link;
            std::unique_ptr<Client> client;
        } lost, stranger, back;
        // the state a login ends in; the pages before it say nothing meanwhile, and their tokens let them for 600 s
        const auto join = [&](Page& p, std::uint64_t client_id, std::uint64_t account, std::uint64_t character) {
            p.link = web::open_web_link(endpoint, jage::test::kNetworkBudgetMs, error);
            check(p.link != nullptr, kind + "a session opens: " + error);
            if (p.link == nullptr) return ClientState::SendingRequest;
            p.client = std::make_unique<Client>(*p.link);
            check(p.client->connect(ticket(test_key(7), client_id, account, character, unix_now(), 600), jage::platform::monotonic_ns(), endpoint.server_address()), kind + "a handshake starts");
            const std::int64_t end = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
            while (jage::platform::monotonic_ns() < end && p.client->state() != ClientState::Connected && p.client->state() != ClientState::Disconnected) {
                p.client->update(jage::platform::monotonic_ns());
                server.update(jage::platform::monotonic_ns());
                jage::platform::sleep_ns(200'000);
            }
            return p.client->state();
        };
        check(join(lost, 1, 12, 45) == ClientState::Connected, kind + "a player fills the server");
        check(join(stranger, 2, 13, 46) == ClientState::Disconnected && stranger.client->last_reason() == DisconnectReason::Denied, kind + "a stranger is denied");
        check(join(back, 3, 12, 45) == ClientState::Connected, kind + "the player is back");
    }
}

// The operator's query names the limit of logins, and beside it the slots, of which a returning player makes one more.
JAGE_TEST(udp, the_stats_query_names_the_limit_and_the_slots) {
    const auto unix_now = [] { return static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000); };
    UdpLink at;
    check(at.open(Address::ipv4(127, 0, 0, 1, 0)), "the server binds");
    ServerConfig sc;
    sc.token_keys = {{0, test_key(7)}};
    sc.public_addresses = {Address::local(1)};
    sc.max_clients = 1;
    Server server(std::move(sc));
    server.add_link(at);
    struct Player {
        UdpLink link;
        std::unique_ptr<Client> client;
    } lost, back;
    std::uint64_t id = 1;
    for (Player* p : {&lost, &back}) {
        check(p->link.open(Address::ipv4(127, 0, 0, 1, 0)), "a client binds");
        p->client = std::make_unique<Client>(p->link);
        check(p->client->connect(ticket(test_key(7), id++, 12, 45, unix_now(), 600), jage::platform::monotonic_ns(), at.local_address()), "a handshake starts");
        for (const std::int64_t end = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs; jage::platform::monotonic_ns() < end && p->client->state() != ClientState::Connected;) {
            p->client->update(jage::platform::monotonic_ns());
            server.update(jage::platform::monotonic_ns());
            jage::platform::sleep_ns(200'000);
        }
        check(p->client->state() == ClientState::Connected, "the player is in");
    }
    std::atomic<bool> asked{false};
    jage::test::Thread run([&] {
        while (!asked) {
            server.update(jage::platform::monotonic_ns());
            jage::platform::sleep_ns(200'000);
        }
    });
    std::string json;
    check(query_server_stats(at.local_address(), test_key(7), 0, json, jage::test::kNetworkBudgetMs), "the server answers");
    asked = true;
    run.join();
    check(json.find("\"clients\":2,\"max_clients\":1,\"slots\":2,") != std::string::npos, "with its limit and its slots: " + json.substr(0, 80));
}
