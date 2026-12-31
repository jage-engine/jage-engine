#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/link.hpp"
#include "jage/net/simulator.hpp"
#include "jage/net/token.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/character.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/loopback.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

struct HoldHail {
    std::uint32_t n = 0;
};
struct HoldCall {
    std::uint32_t n = 0;
};
struct HoldBulk {
    std::uint32_t words[512] = {};
};
struct HoldFlag {
    std::uint32_t n = 0;
};
struct HoldStart {
    std::uint32_t n = 0;
};
struct HoldGone {
    std::uint32_t n = 0;
};
JAGE_SCHEMA_TRAITS(HoldStart);
JAGE_SCHEMA_TRAITS(HoldGone);
JAGE_COMPONENT_IMPL(HoldGone, 1) {
    b.internal();
    JAGE_FIELD(n);
}
JAGE_EVENT_IMPL(HoldStart, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    b.admission();
    JAGE_FIELD(n);
}
JAGE_SCHEMA_TRAITS(HoldHail);
JAGE_SCHEMA_TRAITS(HoldCall);
JAGE_SCHEMA_TRAITS(HoldBulk);
JAGE_SCHEMA_TRAITS(HoldFlag);

JAGE_EVENT_IMPL(HoldHail, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(n);
}
JAGE_EVENT_IMPL(HoldCall, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(n);
}
JAGE_EVENT_IMPL(HoldBulk, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(words);
}
JAGE_COMPONENT_IMPL(HoldFlag, 1) {
    b.internal();
    JAGE_FIELD(n);
}
struct HoldNotice {
    std::uint32_t n = 0;
};
struct HoldMark {
    std::uint32_t n = 0;
    jage::schema::EntityRef ship{};
};
JAGE_SCHEMA_TRAITS(HoldNotice);
JAGE_SCHEMA_TRAITS(HoldMark);
JAGE_EVENT_IMPL(HoldNotice, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ServerToClients);
    JAGE_FIELD(n);
}
JAGE_COMPONENT_IMPL(HoldMark, 1) {
    b.internal();
    JAGE_FIELD(n);
    JAGE_FIELD(ship);
}

using namespace jage::replication;
namespace ecs = jage::ecs;
namespace net = jage::net;
using jage::test::check;

namespace {
ecs::Entity player_prefab(Session& s, bool marked_local = false) {
    const ecs::Entity e = s.world().create<jage::scene::Transform, NetActor>();
    if (marked_local) s.world().add(e, ecs::type_id<NetOwnedLocally>());
    GhostConfig c;
    c.name = "hosting.player";  // its hash has the top bit set
    c.mode = NetGhostMode::OwnerPredicted;
    if (s.server() != nullptr) (void)s.server()->register_prefab(e, c);
    else (void)s.client()->register_prefab(e, c);
    return e;
}

template <typename T> std::size_t count(ecs::World& w) {
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<T>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    return q.entity_count();
}

// Steps the server and the clients on the real clock until every client is in game on both sides, however late the loopback delivers: the caller's clock moves by the time that passed.
bool step_until_in_game(Session& server, std::int64_t& now, std::initializer_list<Session*> clients) {
    return jage::test::step_real_until(now, [&](std::int64_t at) { server.update(at); for (Session* c : clients) c->update(at); }, [&] {
        ecs::World& sw = server.world();
        for (Session* c : clients) {
            const ecs::Entity conn = c->client() != nullptr ? c->client()->connection() : ecs::Entity{};
            if (!c->world().alive(conn) || !c->world().has<NetInGame>(conn)) return false;
            const NetConnectionId* id = c->world().get_read<NetConnectionId>(conn);
            const ecs::Entity sc = id != nullptr ? server.server()->connection(id->value) : ecs::Entity{};
            if (!sw.alive(sc) || !sw.has<NetInGame>(sc) || !sw.has<NetApproved>(sc)) return false;
        }
        return true;
    });
}

// On the real clock until each client holds `players` players and steers one: the other client's player reaches it in a later snapshot.
bool step_until_players(Session& server, std::int64_t& now, std::initializer_list<Session*> clients, std::size_t players) {
    return jage::test::step_real_until(now, [&](std::int64_t at) { server.update(at); for (Session* c : clients) c->update(at); }, [&] {
        for (Session* c : clients) {
            const NetCommandTarget* t = c->world().get_read<NetCommandTarget>(c->client()->connection());
            if (count<NetActor>(c->world()) != players || t == nullptr || t->target.id == 0) return false;
        }
        return true;
    });
}

// The setup of a hosted server and of each joined client of a LocalHost.
void hosted_pair(Session& s) {
    if (s.server() != nullptr) check(host(s, "harbour"), "a server session is hosted");
    const ecs::Entity prefab = player_prefab(s);
    if (s.server() != nullptr) {
        const ecs::Entity ref = s.world().create<NetPlayerPrefab>();
        s.world().get<NetPlayerPrefab>(ref)->prefab = jage::schema::EntityRef{prefab.id()};
    } else {
        check(join(s), "a client session joins");
    }
}
// A ghost every client interpolates, told from the players' by its kind.
ecs::Entity flag_prefab(Session& s) {
    const ecs::Entity e = s.world().create<jage::scene::Transform, NetActor>();
    s.world().get<NetActor>(e)->kind = NetActorKind::Npc;
    GhostConfig c;
    c.name = "hosting.flag";
    c.mode = NetGhostMode::Interpolated;
    if (s.server() != nullptr) (void)s.server()->register_prefab(e, c);
    else (void)s.client()->register_prefab(e, c);
    return e;
}

std::uint64_t flag_type() { return jage::core::fnv1a64("hosting.flag") & ~(std::uint64_t{1} << 63); }

// The flag's id on a client, 0 while it holds no flag.
std::uint64_t flag_id(ecs::World& w) {
    std::uint64_t id = 0;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetActor>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (v.get_read<NetActor>()[i].kind == NetActorKind::Npc) id = v.get_read<NetActor>()[i].id.hash;
    });
    return id;
}

std::uint32_t interpolation_tick(ecs::World& w) {
    std::uint32_t t = 0;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = v.get_read<NetTime>()[0].interpolation_tick.value; });
    return t;
}

bool in_game(Session& c) {
    const ecs::Entity conn = c.client() != nullptr ? c.client()->connection() : ecs::Entity{};
    return c.world().alive(conn) && c.world().has<NetInGame>(conn);
}

std::array<std::uint8_t, net::kConnectTokenBytes> token_for(const net::Address& at, std::uint64_t client_id) {
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    net::TokenRequest req;
    req.client_id = client_id;
    req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
    req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;
    req.servers = std::span<const net::Address>(&at, 1);
    req.key_id = kLocalKeyId;
    check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
    return token;
}

// A hosted server on UDP with the player prefab and the flag's.
void udp_server(Session& server, net::Address& at) {
    check(host(server, server.name()), "a server session is hosted");
    std::string error;
    check(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
    const ecs::Entity prefab = player_prefab(server);
    const ecs::Entity ref = server.world().create<NetPlayerPrefab>();
    server.world().get<NetPlayerPrefab>(ref)->prefab = jage::schema::EntityRef{prefab.id()};
    (void)flag_prefab(server);
    at = server.listen_address();
}

SessionOptions fixed_rate_client(std::int64_t& frame) {
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&frame] { return frame; };
    co.real_clock_beyond_process = true;
    return co;
}
}  // namespace

// A hosted server admits a guest and an account holder; each joined client steers its own player and presents.
JAGE_TEST(hosting, a_hosted_server_admits_joined_clients_and_spawns_their_players) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "harbour";
    so.clock = [&] { return now; };
    Session server(so);
    check(host(server, "harbour"), "a server session is hosted");
    std::string error;
    check(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
    const ecs::Entity prefab = player_prefab(server);
    const ecs::Entity ref = server.world().create<NetPlayerPrefab>();
    server.world().get<NetPlayerPrefab>(ref)->prefab = jage::schema::EntityRef{prefab.id()};
    const net::Address at = server.listen_address();

    std::unique_ptr<Session> clients[2];
    int presented[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        SessionOptions co;
        co.role = NetRole::Client;
        co.clock = [&] { return now; };
        clients[i] = std::make_unique<Session>(co);
        (void)player_prefab(*clients[i]);
        check(join(*clients[i]), "a client session joins");
        jage::sim::System view;
        view.name = "hosting.view";
        view.group = jage::sim::Group::Presentation;
        view.main = [](ecs::World&, const jage::sim::Tick&, void* user) { ++*static_cast<int*>(user); };
        view.user = &presented[i];
        (void)clients[i]->simulation().add(std::move(view));
        std::array<std::uint8_t, net::kConnectTokenBytes> token{};
        net::TokenRequest req;
        req.client_id = 100 + static_cast<std::uint64_t>(i);
        req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
        req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;  // the token outlasts a stalled loopback
        req.servers = std::span<const net::Address>(&at, 1);
        req.key_id = kLocalKeyId;
        // the second client carries the claims an account service would seal: account 7, character 42, a game master
        if (i == 1) write_ticket(NetTicket{7, 42, kTicketGameMaster}, req.user_data);
        check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
        check(clients[i]->connect_udp(token, error), "the client connects");
    }
    check(step_until_in_game(server, now, {clients[0].get(), clients[1].get()}), "both clients are in game");
    check(step_until_players(server, now, {clients[0].get(), clients[1].get()}, 2), "each client holds both players");
    presented[0] = presented[1] = 0;
    for (int step = 0; step < 600; ++step) {
        now += 1'000'000'000 / 60;
        server.update(now);
        for (auto& c : clients) c->update(now);
        jage::platform::sleep_ns(1'000'000);
    }
    ecs::World& sw = server.world();
    check(count<NetListening>(sw) == 1, "the hosted server signals that it listens");
    ecs::Query info(sw, ecs::QueryDesc{{ecs::type_id<NetServerInfo>()}, {}, {}, {}, false});
    bool named = false;
    info.each_chunk([&](ecs::ChunkView& v) { named = v.count == 1 && v.get_read<NetServerInfo>()[0].port == at.port && jage::schema::intern_text(v.get_read<NetServerInfo>()[0].name) == "harbour"; });
    check(named, "its info names it and its port");
    check(count<NetAdmission>(sw) == 0 && count<NetApproved>(sw) == 2, "both requests were answered by the default admission");
    check(count<NetActor>(sw) == 2, "each admitted connection got its player");
    ecs::Query accounts(sw, ecs::QueryDesc{{ecs::type_id<NetAccount>()}, {}, {}, {}, false});
    bool claims = false;
    accounts.each_chunk([&](ecs::ChunkView& v) { claims = v.count == 1 && v.get_read<NetAccount>()[0].account == 7 && v.get_read<NetAccount>()[0].character == 42 && v.get_read<NetAccount>()[0].game_master; });
    check(claims, "the account holder's claims reach its connection, the guest has none");
    for (auto& c : clients) {
        ecs::World& cw = c->world();
        const ecs::Entity conn = c->client()->connection();
        check(cw.has<NetInGame>(conn), "the joined client is in game");
        check(count<NetActor>(cw) == 2, "it holds both players");
        const NetCommandTarget* t = cw.get_read<NetCommandTarget>(conn);
        check(t != nullptr && t->target.id != 0 && cw.has<NetOwnedLocally>(ecs::Entity::from_id(t->target.id)), "it steers its own player actor");
    }
    check(presented[0] == 600 && presented[1] == 600, "a client world presents once per update");
}

JAGE_TEST(hosting, a_token_of_the_own_process_outlives_a_long_opening_of_its_worlds) {
    const net::Address server = net::Address::local(1);
    const auto token = local_token(7, std::span<const net::Address>(&server, 1));
    net::ConnectToken read;
    check(net::parse_connect_token(token, read) && read.expire_unix - read.create_unix == net::kMaxTokenExpireSeconds, "a local token stands as long as a token may");
}

// A prefab built with the owned-locally mark still marks only the client's own ghost, so it steers its own actor.
// The servers C# creates and the C# issuer read one key from the environment, under the CLI's default key id.
JAGE_TEST(hosting, the_environment_token_key_defaults_to_the_key_id_the_cli_seals_under) {
    namespace platform = jage::platform;
    net::TokenKey key;
    std::string error;
    check(platform::unset_env("JAGE_TOKEN_KEY") && platform::unset_env("JAGE_TOKEN_KEY_ID"), "the environment is clean");
    check(environment_token_key(key, error) == EnvironmentKey::Unset, "no key: unset, no error");
    check(platform::set_env("JAGE_TOKEN_KEY", std::string(64, 'a')), "a key");
    check(environment_token_key(key, error) == EnvironmentKey::Read && key.id == net::kDefaultTokenKeyId && key.key[31] == 0xaa, "read under the default key id");
    check(platform::set_env("JAGE_TOKEN_KEY_ID", "7") && environment_token_key(key, error) == EnvironmentKey::Read && key.id == 7, "a named key id");
    check(platform::set_env("JAGE_TOKEN_KEY_ID", "255") && environment_token_key(key, error) == EnvironmentKey::Invalid && error.find("0 to 254") != std::string::npos,
          "255 is the local issuer's");
    check(platform::set_env("JAGE_TOKEN_KEY_ID", "1") && platform::set_env("JAGE_TOKEN_KEY", std::string(63, 'a') + "g") && environment_token_key(key, error) == EnvironmentKey::Invalid,
          "a key that is not hex");
    check(platform::unset_env("JAGE_TOKEN_KEY") && platform::unset_env("JAGE_TOKEN_KEY_ID"), "the environment is clean again");
}

JAGE_TEST(hosting, only_the_owned_ghost_is_owned_locally_whatever_its_prefab_carries) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.clock = [&] { return now; };
    Session server(so);
    check(host(server, "harbour"), "a server session is hosted");
    std::string error;
    check(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
    const ecs::Entity prefab = player_prefab(server, true);
    const ecs::Entity ref = server.world().create<NetPlayerPrefab>();
    server.world().get<NetPlayerPrefab>(ref)->prefab = jage::schema::EntityRef{prefab.id()};
    const net::Address at = server.listen_address();
    std::unique_ptr<Session> clients[2];
    for (int i = 0; i < 2; ++i) {
        SessionOptions co;
        co.role = NetRole::Client;
        co.clock = [&] { return now; };
        clients[i] = std::make_unique<Session>(co);
        (void)player_prefab(*clients[i], true);
        check(join(*clients[i]), "a client session joins");
        std::array<std::uint8_t, net::kConnectTokenBytes> token{};
        net::TokenRequest req;
        req.client_id = 200 + static_cast<std::uint64_t>(i);
        req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
        req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;  // the token outlasts a stalled loopback
        req.servers = std::span<const net::Address>(&at, 1);
        req.key_id = kLocalKeyId;
        check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
        check(clients[i]->connect_udp(token, error), "the client connects");
    }
    check(step_until_in_game(server, now, {clients[0].get(), clients[1].get()}), "both clients are in game");
    check(step_until_players(server, now, {clients[0].get(), clients[1].get()}, 2), "each client holds both players");
    for (int step = 0; step < 600; ++step) {
        now += 1'000'000'000 / 60;
        server.update(now);
        for (auto& c : clients) c->update(now);
        jage::platform::sleep_ns(1'000'000);
    }
    for (auto& c : clients) {
        ecs::World& cw = c->world();
        const ecs::Entity conn = c->client()->connection();
        check(count<NetActor>(cw) == 2, "the client holds both players");
        check(count<NetOwnedLocally>(cw) == 1, "only its own player is owned locally");
        const NetCommandTarget* t = cw.get_read<NetCommandTarget>(conn);
        const NetOwner* o = t != nullptr && t->target.id != 0 ? cw.get_read<NetOwner>(ecs::Entity::from_id(t->target.id)) : nullptr;
        const NetConnectionId* id = cw.get_read<NetConnectionId>(conn);
        check(o != nullptr && id != nullptr && o->connection == id->value, "its command target is its own player");
    }
}

namespace {
// A client's UDP link that drops every datagram it receives once `drop` is set.
class DropLink final : public net::Link {
public:
    bool drop = false;
    bool open() { return udp_.open(net::Address::ipv4(0, 0, 0, 0, 0)); }
    bool send(const net::Address& to, std::span<const std::uint8_t> d) override { return udp_.send(to, d); }
    std::ptrdiff_t receive(net::Address& from, std::span<std::uint8_t> out) override {
        const std::ptrdiff_t n = udp_.receive(from, out);
        return n > 0 && drop ? 0 : n;
    }
    [[nodiscard]] net::Address local_address() const override { return udp_.local_address(); }
private:
    net::UdpLink udp_;
};

// A client's UDP link that holds what the client sends while `hold()` is true and sends it in order at its next use after.
class LateLink final : public net::Link {
public:
    std::function<bool()> hold;
    bool open() { return udp_.open(net::Address::ipv4(0, 0, 0, 0, 0)); }
    bool send(const net::Address& to, std::span<const std::uint8_t> d) override {
        if (hold && hold()) {
            held_.push_back({to, std::vector<std::uint8_t>(d.begin(), d.end())});
            ++held_total;
            return true;
        }
        flush();
        return udp_.send(to, d);
    }
    std::ptrdiff_t receive(net::Address& from, std::span<std::uint8_t> out) override {
        if (!hold || !hold()) flush();
        return udp_.receive(from, out);
    }
    [[nodiscard]] net::Address local_address() const override { return udp_.local_address(); }
    std::size_t held_total = 0;
private:
    struct Held {
        net::Address to;
        std::vector<std::uint8_t> bytes;
    };
    void flush() {
        for (const Held& h : held_) (void)udp_.send(h.to, h.bytes);
        held_.clear();
    }
    net::UdpLink udp_;
    std::vector<Held> held_;
};
}  // namespace

// The client reads the welcome before the server read its version: the in-game wait returns only once the server admitted it and spawned its body.
JAGE_TEST(hosting, the_in_game_wait_holds_until_the_server_admitted_a_client_whose_version_arrives_late) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "late-version";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    auto link = std::make_unique<LateLink>();
    LateLink* late = link.get();
    check(link->open(), "the client's socket opens");
    late->hold = [&] {
        const net::Client* t = client.transport_client();
        return t != nullptr && t->state() == net::ClientState::Connected && !in_game(client);
    };
    check(client.connect(token_for(at, 540), std::move(link)), "the client connects");
    check(step_until_in_game(server, now, {&client}), "it is in game");
    check(late->held_total != 0, "the client's version reached the server after the client read its welcome");
    ecs::World& sw = server.world();
    const NetConnectionId* id = client.world().get_read<NetConnectionId>(client.client()->connection());
    const ecs::Entity sc = id != nullptr ? server.server()->connection(id->value) : ecs::Entity{};
    check(sw.alive(sc) && sw.has<NetApproved>(sc), "the server admitted the client");
    const NetCommandTarget* body = sw.alive(sc) ? sw.get_read<NetCommandTarget>(sc) : nullptr;
    check(body != nullptr && body->target.id != 0 && sw.alive(ecs::Entity::from_id(body->target.id)), "the server holds the client's body");
    late->hold = {};
}

// A datagram lost for good fails the delivery wait once within its budget and every later wait at once, so a run of frames fails in one budget.
JAGE_TEST(hosting, a_lost_datagram_fails_the_delivery_wait_once_and_at_once_after_it) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "delivery";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    auto link = std::make_unique<DropLink>();
    DropLink* drop = link.get();
    check(link->open(), "the client's socket opens");
    const std::array<std::uint8_t, net::kConnectTokenBytes> token = token_for(at, 530);
    check(client.connect(token, std::move(link)), "the client connects");
    check(step_until_in_game(server, now, {&client}), "it is in game");
    constexpr std::int64_t kBudget = 300'000'000;
    jage::test::Delivery delivered(kBudget);
    check(delivered(server, {&client}), "nothing is lost yet");
    drop->drop = true;
    const std::uint64_t sent = server.transport_server()->connection_stats(client.transport_client()->client_index()).packets_sent;
    for (int f = 0; f < 120 && server.transport_server()->connection_stats(client.transport_client()->client_index()).packets_sent == sent; ++f) server.update(now += 1'000'000'000 / 60);
    check(server.transport_server()->connection_stats(client.transport_client()->client_index()).packets_sent > sent, "the server sends a packet the client's link drops");
    const std::int64_t t0 = jage::platform::monotonic_ns();
    const bool first = delivered(server, {&client});
    const std::int64_t t1 = jage::platform::monotonic_ns();
    server.update(now += 1'000'000'000 / 60);
    const bool second = delivered(server, {&client});
    const std::int64_t t2 = jage::platform::monotonic_ns();
    std::printf("    a lost datagram: the first wait %.1f ms, the next %.3f ms\n", static_cast<double>(t1 - t0) / 1e6, static_cast<double>(t2 - t1) / 1e6);
    check(!first && t1 - t0 >= kBudget, "the wait after the loss fails at its budget");
    check(!second && t2 - t1 < kBudget / 2, "the next wait fails at once");
}

// The time scale on every world: at 0 the server's and the client's ticks stand while their transports keep the
// connection, back at 1 both go on from where they stood; 0.5 runs the server at half its rate.
JAGE_TEST(hosting, a_session_follows_its_simulations_time_scale_and_keeps_its_connection_paused) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.clock = [&] { return now; };
    Session server(so);
    check(host(server, "harbour"), "a server session is hosted");
    std::string error;
    check(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
    const ecs::Entity prefab = player_prefab(server);
    const ecs::Entity ref = server.world().create<NetPlayerPrefab>();
    server.world().get<NetPlayerPrefab>(ref)->prefab = jage::schema::EntityRef{prefab.id()};
    const net::Address at = server.listen_address();
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    net::TokenRequest req;
    req.client_id = 300;
    req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
    req.servers = std::span<const net::Address>(&at, 1);
    req.key_id = kLocalKeyId;
    check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
    check(client.connect_udp(token, error), "the client connects");
    check(step_until_in_game(server, now, {&client}), "the client is in game");
    jage::test::Delivery delivered;
    auto run = [&](int frames) {
        for (int step = 0; step < frames; ++step) {
            now += 1'000'000'000 / 60;
            server.update(now);
            client.update(now);
            if (!delivered.failed()) check(delivered(server, {&client}), "what each side sent arrives before the clock moves on");
        }
    };
    run(300);
    const ecs::Entity conn = client.client()->connection();
    const std::uint64_t server_before = server.simulation().step(), client_before = client.simulation().stats().steps;
    check(client.world().has<NetInGame>(conn), "the client is in game");
    (void)server.simulation().set_time_scale(0);
    (void)client.simulation().set_time_scale(0);
    run(60 * 40);  // 40 seconds, longer than the transport's timeout
    check(server.simulation().step() == server_before && client.simulation().stats().steps == client_before, "paused, neither world steps");
    check(client.world().get_read<NetConnection>(conn)->state == NetLinkState::Connected, "the paused client stays connected");
    (void)server.simulation().set_time_scale(1);
    (void)client.simulation().set_time_scale(1);
    run(120);
    const std::uint64_t ran = server.simulation().step() - server_before;
    check(ran >= 55 && ran <= 65, "back at 1 the server runs on from its tick, not catching up the pause");
    const std::uint64_t client_ran = client.simulation().stats().steps - client_before;
    check(client_ran >= 55 && client_ran <= 70 && client.world().get_read<NetConnection>(conn)->state == NetLinkState::Connected, "the client steps on from its tick, connected");
    (void)server.simulation().set_time_scale(0.5);
    const std::uint64_t half_before = server.simulation().step();
    run(120);
    const std::uint64_t half = server.simulation().step() - half_before;
    check(half >= 27 && half <= 33, "at 0.5 the server steps at half its rate");
}

// Bug: a client session presented its scaled time, which the simulation counts as real seconds and a script's wait scales once more.
JAGE_TEST(hosting, a_clients_frame_counts_real_seconds_at_every_time_scale) {
    constexpr std::int64_t kFrame = 1'000'000'000 / 60;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = hosted_pair;
    LocalHost local(o);
    auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            local.update(now);
        }
    };
    run(120);
    for (const double scale : {1.0, 0.5, 2.0, 0.0}) {
        (void)local.server().simulation().set_time_scale(scale);
        (void)local.client(0).simulation().set_time_scale(scale);
        run(2);
        const double seconds = local.client(0).simulation().frame_seconds();
        std::printf("  scale %.1f: a frame counts %.9f s\n", scale, seconds);
        check(std::fabs(seconds - static_cast<double>(kFrame) / 1e9) < 1e-12, "the client's frame counts its real time");
    }
}

// A paused client's target tick follows the transport's round trip estimate, which keeps moving while its clock stands: it still takes no step.
JAGE_TEST(hosting, a_paused_client_takes_no_step_when_its_round_trip_estimate_rises) {
    constexpr std::int64_t kFrame = 1'000'000'000 / 60;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = hosted_pair;
    LocalHost local(o);
    auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            local.update(now);
        }
    };
    run(300);
    Session& client = local.client(0);
    check(client.client()->synchronised(), "the client is synchronised to the server's tick");
    const double rtt_before = client.client()->transport().connection_stats().rtt_ms;
    const std::uint64_t server_before = local.server().simulation().step(), client_before = client.simulation().stats().steps;
    (void)local.server().simulation().set_time_scale(0);
    (void)client.simulation().set_time_scale(0);
    net::SimProfile slow;
    slow.latency_ms = 150;  // 300 ms round trip, nine ticks at 30 Hz
    check(local.set_profile(0, slow, slow), "the link gets a slower profile");
    run(60 * 20);
    check(client.client()->transport().connection_stats().rtt_ms > rtt_before + 200, "the paused transport measures the slower round trip");
    check(local.server().simulation().step() == server_before && client.simulation().stats().steps == client_before, "paused, neither world steps");
    check(client.world().get_read<NetConnection>(client.client()->connection())->state == NetLinkState::Connected, "the paused client stays connected");
    (void)local.server().simulation().set_time_scale(1);
    (void)client.simulation().set_time_scale(1);
    run(180);
    // 3 s at 30 Hz is 90 steps; the client takes a few more to aim at the slower link again, not the 600 of the pause
    const std::uint64_t server_ran = local.server().simulation().step() - server_before, client_ran = client.simulation().stats().steps - client_before;
    check(server_ran >= 85 && server_ran <= 95, "back at 1 the server runs on from its tick, not catching up the pause");
    check(client_ran >= 85 && client_ran <= 100, "back at 1 the client runs on from its tick and aims at the slower link, not catching up the pause");
}

// A client aims the server's one way trip ahead of it in ticks of the scaled clock: at 0.5 over a 300 ms round trip, half the ticks it is at 1.
JAGE_TEST(hosting, a_client_at_half_time_scale_aims_the_scaled_one_way_trip_ahead_of_the_server) {
    constexpr std::int64_t kFrame = 1'000'000'000 / 60;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = hosted_pair;
    LocalHost local(o);
    auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            local.update(now);
        }
    };
    run(120);
    (void)local.server().simulation().set_time_scale(0.5);
    (void)local.client(0).simulation().set_time_scale(0.5);
    net::SimProfile slow;
    slow.latency_ms = 150;  // 300 ms round trip
    check(local.set_profile(0, slow, slow), "the link gets a slower profile");
    run(60 * 20);
    double ahead = 0;
    const std::uint64_t server_before = local.server().simulation().step(), client_before = local.client(0).simulation().stats().steps;
    for (int i = 0; i < 120; ++i) {
        run(1);
        ahead += static_cast<double>(local.client(0).client()->predicted_tick().value) - static_cast<double>(local.server().server()->tick().value);
    }
    ahead /= 120;
    const ClientStats& stats = local.client(0).client()->stats();
    check(stats.rtt_ms > 300, "the transport measures the slow link");
    // no commands are sent, so the lead runs to its cap: what stands beyond it is the trip, half of the real time round trip's ticks at 0.5
    const double trip = stats.rtt_ms * 30 / 1000 * 0.5 / 2;
    std::printf("  half time scale: %.2f ticks ahead, lead %.2f, trip %.2f\n", ahead, static_cast<double>(stats.lead_ticks), trip);
    // the floor's tick and the held estimate's quarter; the placement is part of lead_ticks (manual 27)
    check(std::fabs(ahead - stats.lead_ticks - trip) < 1 + 0.25, "the client aims the scaled one-way trip ahead of the server");
    const std::uint64_t server_steps = local.server().simulation().step() - server_before, client_steps = local.client(0).simulation().stats().steps - client_before;
    check(server_steps >= 28 && server_steps <= 32 && client_steps >= 28 && client_steps <= 32, "both worlds step at half their rate");
}

// The harness reads a network: a reply waits for the server's pump and the client's poll and nothing more, as on a real socket.
JAGE_TEST(hosting, a_simulated_link_reads_its_route_plus_at_most_the_pump_waits) {
    constexpr std::int64_t kServerFrame = 1'000'000'000 / 60;
    constexpr std::int64_t kDelay = 47'000'000;  // off both frame grids, so no figure sits on a pump's boundary
    const auto up_to = [](std::int64_t t, std::int64_t grid) { return (t + grid - 1) / grid * grid; };
    for (const std::int64_t client_frame : {kServerFrame, std::int64_t{100'000'000}, std::int64_t{150'000'000}}) {
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 1;
        o.clock = [&] { return now; };
        o.setup = hosted_pair;
        LocalHost local(o);
        net::SimProfile link;
        link.latency_ms = static_cast<double>(kDelay) / 1e6;
        check(local.set_profile(0, link, link), "a link of 47 ms each way");
        for (int i = 0; i < 180; ++i) {
            now += kServerFrame;
            local.update(now);
        }
        std::int64_t next_server = now, next_client = now;
        const std::int64_t end = now + 6'000'000'000;
        while (now < end) {
            now = std::min(next_server, next_client);
            if (now == next_client) {
                local.client(0).update(now);
                next_client += client_frame;
            }
            if (now == next_server) {
                local.update_server(now);
                next_server += kServerFrame;
            }
        }
        // a client frame starts on a server frame: the datagram waits for the server's pump after its delay, the reply for the client's poll after its own
        const double model = static_cast<double>(up_to(up_to(kDelay, kServerFrame) + kDelay, client_frame)) / 1e6;
        const double frame_ms = static_cast<double>(client_frame) / 1e6, server_ms = static_cast<double>(kServerFrame) / 1e6;
        const double rtt = local.client(0).transport_client()->connection_stats().rtt_ms;
        std::printf("  client frames of %.1f ms: round trip %.1f ms (route 94, the pumps' model %.1f, bound %.1f)\n", frame_ms, rtt, model, 94 + frame_ms + server_ms);
        check(std::fabs(rtt - model) < 0.5, "the round trip is the route rounded up to the server's pump, then to the client's poll");
        check(rtt <= 94 + frame_ms + server_ms, "so at most one client frame and one server frame above the route");
    }
}

// A client paused alone polls nothing: what came before it is out of sending waits in the transport, the connection holds, and on resume it drains and is in sending again.
JAGE_TEST(hosting, a_client_paused_alone_keeps_its_connection_and_drains_what_waited_when_it_steps_on) {
    constexpr std::int64_t kFrame = 1'000'000'000 / 60;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = hosted_pair;
    LocalHost local(o);
    auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            local.update(now);
        }
    };
    auto buffered = [&] { return local.client(0).client()->transport().connection_stats().receive_buffered_bytes; };
    run(300);
    Session& client = local.client(0);
    const std::uint64_t client_before = client.simulation().stats().steps, server_before = local.server().simulation().step();
    (void)client.simulation().set_time_scale(0);
    run(9 * 60);
    const std::uint64_t waiting = buffered();
    run(51 * 60);
    const std::uint64_t waited = buffered();
    check(client.simulation().stats().steps == client_before, "the paused client takes no step");
    check(local.server().simulation().step() - server_before >= 1750, "the server runs on");
    check(client.world().get_read<NetConnection>(client.client()->connection())->state == NetLinkState::Connected, "the client stays connected");
    check(waiting > 0 && waited >= waiting && waited < 2 * waiting, "its messages wait unpolled, and no more come once it is out of sending");
    (void)client.simulation().set_time_scale(1);
    run(180);
    std::printf("  %llu bytes wait after 9 s, %llu after 60 s, %llu are left on resume\n", static_cast<unsigned long long>(waiting), static_cast<unsigned long long>(waited), static_cast<unsigned long long>(buffered()));
    check(buffered() < waiting, "back at 1 the client drains what waited");
    const ServerStats& sent = local.server().server()->stats();
    check(sent.taken_out == 1 && sent.out_of_sending == 0, "and is in sending again");
}

// A world's clock is its source's reading until the source changes, then continues from its newest reading: no step back, no jump.
JAGE_TEST(hosting, a_world_clock_continues_from_its_newest_reading_over_a_new_source) {
    WorldClock c;
    JAGE_CHECK(c.now(5'000'000'000LL) == 5'000'000'000LL);
    c.switch_source(1'000'000'000LL);
    JAGE_CHECK(c.now(1'000'000'000LL) == 5'000'000'000LL);
    JAGE_CHECK(c.now(1'016'666'667LL) == 5'016'666'667LL);
    c.switch_source(9'000'000'000LL);
    JAGE_CHECK(c.now(9'000'000'000LL) == 5'016'666'667LL);
    JAGE_CHECK(c.now(9'500'000'000LL) == 5'516'666'667LL);
    JAGE_CHECK(c.now(8'000'000'000LL) == 5'516'666'667LL);
    WorldClock unread;
    unread.switch_source(9'000'000'000LL);
    JAGE_CHECK(unread.now(1'000'000'000LL) == 1'000'000'000LL);
}

// A client under a fixed-rate host's frame clock, unpaced at hundreds of frames a second, joins a server of another process: it runs
// on the real clock, so the flag's id, which changes once, never shows its old value again and the interpolation tick never goes back.
JAGE_TEST(hosting, a_fixed_rate_client_of_another_process_never_shows_a_changed_value_again) {
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "elsewhere";
    Session server(so);  // in no session registry: another process to the client
    net::Address at;
    udp_server(server, at);
    std::int64_t frame = jage::platform::monotonic_ns();
    Session client(fixed_rate_client(frame));
    (void)player_prefab(client);
    (void)flag_prefab(client);
    check(join(client), "a client session joins");
    std::string error;
    check(client.connect_udp(token_for(at, 400), error), "the client connects");
    check(client.beyond_process(), "a client whose server lives in another process is on the real clock");
    const std::uint64_t before = jage::schema::intern("hosting.flag.before").hash, after = jage::schema::intern("hosting.flag.after").hash;
    const std::int64_t give_up = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    std::int64_t spawned = 0, changed = 0;
    ecs::Entity flag{};
    std::uint32_t last_tick = 0;
    constexpr int kFramesAfterSeen = 180;
    int flips = 0, back = 0, frames = 0, frames_after = 0;
    bool seen_after = false;
    for (;;) {
        const std::int64_t real = jage::platform::monotonic_ns();
        if (real >= give_up || frames_after >= kFramesAfterSeen) break;
        frame += 1'000'000'000 / 60;
        ++frames;
        if (spawned == 0 && in_game(client)) {
            flag = server.server()->spawn(flag_type(), 0);
            server.world().get<NetActor>(flag)->id.hash = before;
            spawned = real;
        }
        if (spawned != 0 && changed == 0 && real - spawned > 1'000'000'000) {
            server.world().get<NetActor>(flag)->id.hash = after;
            changed = real;
        }
        server.update(real);
        client.update();
        const std::uint64_t id = flag_id(client.world());
        if (seen_after) {
            ++frames_after;
            if (id != after) ++flips;
        } else if (id == after) {
            seen_after = true;
        }
        const std::uint32_t tick = interpolation_tick(client.world());
        if (tick != 0 && last_tick != 0 && static_cast<std::int32_t>(tick - last_tick) < 0) ++back;
        if (tick != 0) last_tick = tick;
        jage::platform::sleep_ns(20'000);
    }
    check(changed != 0, "the flag spawned and changed within the network budget");
    check(seen_after, "the client shows the flag's new id");
    check(frames_after >= kFramesAfterSeen, "the fixed-rate frames after the new id ran within the network budget");
    JAGE_CHECK(flips == 0);
    JAGE_CHECK(back == 0);
    std::printf("hosting: %d frames of 1/60 s on the frame clock (%d after the new id), the flag's old id shown %d times after its new one, the interpolation tick back %d times\n", frames, frames_after, flips, back);
}

// A client and its server in one process keep the frame clock over UDP; a client of another process puts the server on the real
// clock with its in-process client, and its leaving puts them back, continued from their newest reading.
JAGE_TEST(hosting, an_in_process_pair_keeps_the_frame_clock_until_another_process_joins_its_server) {
    std::int64_t frame = 1'000'000'000;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "harbour.pair";
    so.clock = [&frame] { return frame; };
    so.real_clock_beyond_process = true;
    const std::uint64_t server_id = register_session(std::make_unique<Session>(so));
    const std::uint64_t client_id = register_session(std::make_unique<Session>(fixed_rate_client(frame)));
    Session& server = *find_session(server_id);
    Session& client = *find_session(client_id);
    net::Address at;
    udp_server(server, at);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    std::string error;
    check(client.connect_udp(token_for(at, 500), error), "the client connects over UDP");
    auto frames_until = [&](auto done) {
        return jage::test::step_paced_until(frame, 1'000'000'000 / 60, [&](std::int64_t) { server.update(); client.update(); }, done);
    };
    check(frames_until([&] { return in_game(client); }), "the in-process client is in game");
    JAGE_CHECK(!client.beyond_process());
    JAGE_CHECK(!server.beyond_process());
    JAGE_CHECK(client.now() == frame);
    JAGE_CHECK(server.now() == frame);

    SessionOptions oo;
    oo.role = NetRole::Client;
    Session other(oo);  // in no session registry: another process to the server
    (void)player_prefab(other);
    check(join(other), "the other process's client joins");
    check(other.connect_udp(token_for(at, 501), error), "it connects");
    check(frames_until([&] { other.update(); return in_game(other); }), "the other process's client is in game");
    JAGE_CHECK(server.beyond_process());
    // frame jumps 10 s while real time sleeps ~10 ms; 5 s guards against a hang (not a measurement), asserting the refreshed peer clock state after stepping
    const std::int64_t real_before = jage::platform::monotonic_ns();
    std::int64_t at_server = server.now(), at_client = client.now();
    frame += 10'000'000'000;
    jage::platform::sleep_ns(10'000'000);
    const std::int64_t after_server = server.now(), after_client = client.now();
    const std::int64_t real_elapsed = jage::platform::monotonic_ns() - real_before;
    JAGE_CHECK(after_server - at_server <= real_elapsed && after_server - at_server < 5'000'000'000);
    JAGE_CHECK(after_client - at_client <= real_elapsed && after_client - at_client < 5'000'000'000);
    JAGE_CHECK(std::llabs(after_client - after_server) <= std::max<std::int64_t>(100'000'000, real_elapsed));
    other.disconnect();
    check(frames_until([&] { other.update(); return !server.beyond_process(); }), "the server is back on the frame clock once the other process left");
    at_server = server.now();
    at_client = client.now();
    frame += 1'000'000'000;
    JAGE_CHECK(server.now() - at_server >= 1'000'000'000);
    JAGE_CHECK(client.now() - at_client >= 1'000'000'000);
    (void)destroy_session(client_id);
    (void)destroy_session(server_id);
}

// Session::update refreshes its peer clock after stepping so beyond_process() reflects a remote connect or disconnect on the same update.
JAGE_TEST(hosting, a_server_switches_to_the_real_clock_on_the_same_update_a_remote_client_connects) {
    std::int64_t frame = 1'000'000'000;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "harbour.same_update";
    so.clock = [&frame] { return frame; };
    so.real_clock_beyond_process = true;
    const std::uint64_t server_id = register_session(std::make_unique<Session>(so));
    Session& server = *find_session(server_id);
    net::Address at;
    udp_server(server, at);
    auto connected_count = [&] {
        std::uint32_t n = 0;
        for (net::ClientIndex i = 0; i < server.transport_server()->max_clients(); ++i)
            if (server.transport_server()->connected(i)) ++n;
        return n;
    };
    SessionOptions oo;
    oo.role = NetRole::Client;
    Session other(oo);
    check(join(other), "the remote client joins");
    std::string error;
    check(other.connect_udp(token_for(at, 502), error), "the remote client connects over UDP");
    bool saw_connect = false;
    const std::int64_t connect_deadline = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    while (!saw_connect && jage::platform::monotonic_ns() < connect_deadline) {
        other.update();
        frame += 1'000'000'000 / 60;
        server.update();
        if (connected_count() > 0) {
            saw_connect = true;
            JAGE_CHECK(server.beyond_process());
        } else {
            jage::platform::sleep_ns(1'000'000);
        }
    }
    JAGE_CHECK(saw_connect);
    // advance one update if needed so disconnect starts from beyond_process() == true even when the connect check failed
    if (!server.beyond_process()) { frame += 1'000'000'000 / 60; server.update(); }
    other.disconnect();
    bool saw_disconnect = false;
    const std::int64_t disconnect_deadline = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    while (!saw_disconnect && jage::platform::monotonic_ns() < disconnect_deadline) {
        other.update();
        server.update();
        if (connected_count() == 0) {
            saw_disconnect = true;
            JAGE_CHECK(!server.beyond_process());
        } else {
            jage::platform::sleep_ns(1'000'000);
        }
    }
    JAGE_CHECK(saw_disconnect);
    (void)destroy_session(server_id);
}

// A host that steps at a fixed rate gives the networked worlds its frame clock, so the same run replays the same.
JAGE_TEST(hosting, the_network_clock_follows_a_fixed_rate_hosts_frame_clock) {
    jage::scripting::set_host_clock(5'000'000'000LL);
    JAGE_CHECK(jage::replication::network_clock_ns() == 5'000'000'000LL);
    jage::scripting::set_host_clock(5'016'666'667LL);
    JAGE_CHECK(jage::replication::network_clock_ns() == 5'016'666'667LL);
    jage::scripting::set_host_clock(-1);
    const std::int64_t real = jage::platform::monotonic_ns();
    jage::test::hang_guard("replication.hosting the network clock against the real one", static_cast<double>(std::llabs(jage::replication::network_clock_ns() - real)) / 1e6, 1000, "ms");
}

// A stepped time below the newest (a later test case that starts its time at 0) starts a new base: the clock goes on from its reading, never back.
namespace {
// puts the process network clock back as the case found it, so no case depends on the order the runner takes them in
struct NetClockGuard {
    jage::replication::detail::NetworkClockState saved = jage::replication::detail::network_clock_state_for_tests();
    NetClockGuard() { jage::replication::detail::set_network_clock_state_for_tests({}); }
    ~NetClockGuard() {
        jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
        jage::replication::detail::set_network_clock_state_for_tests(saved);
    }
    NetClockGuard(const NetClockGuard&) = delete;
    NetClockGuard& operator=(const NetClockGuard&) = delete;
};
struct ClockLines {
    int back = 0, again = 0, counted = 0, unsaid = 0;
    std::string count;
};
void listen_clock_lines(ClockLines& lines) {
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        auto& l = *static_cast<ClockLines*>(user);
        if (d.subsystem != "replication" || !d.message.starts_with("the network clock")) return;
        if (d.severity == jage::core::Severity::Warning) ++l.again;
        else if (d.message.find("from its second stepper") != std::string::npos) { ++l.counted; l.count = std::string(d.message); }
        else if (d.message.find("further step backs, each within") != std::string::npos) { ++l.unsaid; l.count = std::string(d.message); }
        else if (d.message.find("was stepped back from") != std::string::npos) ++l.back;
    }, &lines, nullptr);
}
}  // namespace

JAGE_TEST(hosting, the_network_clock_goes_on_from_its_reading_when_a_stepped_time_goes_back) {
    const NetClockGuard guard;
    ClockLines seen;
    listen_clock_lines(seen);
    const JageApi& api = jage::scripting::api();
    const std::int64_t t0 = 9'000'000'000'000LL;
    api.net_update(t0);
    const std::int64_t r0 = jage::replication::network_clock_ns();
    api.net_update(t0 + 1'000'000'000);
    check(jage::replication::network_clock_ns() == r0 + 1'000'000'000, "the clock moves as the stepped times move");
    api.net_update(t0 + 1'000'000'000);
    check(jage::replication::network_clock_ns() == r0 + 1'000'000'000 && seen.back == 0, "the same time again moves nothing and says nothing");
    api.net_update(0);
    check(jage::replication::network_clock_ns() == r0 + 1'000'000'000 && seen.back == 0, "0 names no time: the worlds update on the reading");
    api.net_update(33'333'333);
    check(jage::replication::network_clock_ns() == r0 + 1'000'000'000 && seen.back == 1 && seen.again == 0, "a time below the newest keeps the reading and says so once: " + std::to_string(seen.back));
    api.net_update(33'333'333 + 500'000'000);
    check(jage::replication::network_clock_ns() == r0 + 1'500'000'000, "and the clock goes on at the pace of the new times");
}

JAGE_TEST(hosting, a_second_stepper_of_the_network_clock_is_one_warning_and_one_count) {
    const NetClockGuard guard;
    ClockLines seen;
    listen_clock_lines(seen);
    const JageApi& api = jage::scripting::api();
    JageSim* world = api.net_world_create(1, "clock", 5, 0);
    check(world != nullptr, "a networked world to end");
    constexpr std::int64_t kStep = 1'000'000'000 / 60, kLead = 1'000'000'000;
    std::int64_t newest = 0;
    bool back = false;
    // a leader a second ahead and a lagger from 0 step it in turn for 50 frames
    for (std::int64_t i = 1; i <= 50; ++i) {
        api.net_update(kLead + i * kStep);
        back = back || jage::replication::network_clock_ns() < newest;
        newest = std::max(newest, jage::replication::network_clock_ns());
        api.net_update(i * kStep);
        back = back || jage::replication::network_clock_ns() < newest;
    }
    check(!back, "the clock never runs back under two steppers");
    check(seen.back == 1 && seen.again == 1 && seen.counted == 0, "the first step back is the Info line, the leader's next time the one Warning, the rest counted: " + std::to_string(seen.back) + " " + std::to_string(seen.again) + " " + std::to_string(seen.counted));
    for (std::int64_t i = 51; i <= 70; ++i) api.net_update(kLead + i * kStep);
    check(seen.again == 1 && seen.counted == 0, "the count waits for the networked worlds to end");
    api.net_world_destroy(world);
    check(seen.again == 1 && seen.counted == 1 && seen.count.find(" 49 further") != std::string::npos, "the last world's end names the 49 counted step backs once: " + seen.count);
}

JAGE_TEST(hosting, a_second_stepper_slower_than_the_window_is_one_warning_at_its_first_step_back) {
    const NetClockGuard guard;
    ClockLines seen;
    listen_clock_lines(seen);
    const JageApi& api = jage::scripting::api();
    JageSim* world = api.net_world_create(1, "clock", 5, 0);
    check(world != nullptr, "a networked world to end");
    constexpr std::int64_t kStep = 1'000'000'000 / 60, kLead = 1'000'000'000;
    // a leader a second ahead every frame, a lagger from 0 every 20th
    int warned_at = 0;
    for (std::int64_t i = 1; i <= 100; ++i) {
        api.net_update(kLead + i * kStep);
        if (i % 20 == 0) api.net_update(i * kStep);
        if (warned_at == 0 && seen.again != 0) warned_at = static_cast<int>(i);
    }
    check(seen.back == 1 && seen.again == 1 && warned_at == 21, "the lagger's first step back is the Info line, the leader's next time the one Warning: " + std::to_string(seen.back) + " " + std::to_string(seen.again) + " at " + std::to_string(warned_at));
    api.net_world_destroy(world);
    check(seen.counted == 1 && seen.count.find(" 4 further") != std::string::npos, "its four later step backs are named once at the last world's end: " + seen.count);
}

JAGE_TEST(hosting, a_second_stepper_ahead_of_the_other_is_one_warning_at_its_first_return) {
    const NetClockGuard guard;
    ClockLines seen;
    listen_clock_lines(seen);
    const JageApi& api = jage::scripting::api();
    JageSim* world = api.net_world_create(1, "clock", 5, 0);
    check(world != nullptr, "a networked world to end");
    constexpr std::int64_t kStep = 1'000'000'000 / 60, kLead = 1'000'000'000;
    // a caller every frame, a second a second ahead of it every 20th
    int warned_at = 0;
    for (std::int64_t i = 1; i <= 100; ++i) {
        api.net_update(i * kStep);
        if (i % 20 == 0) api.net_update(kLead + i * kStep);
        if (warned_at == 0 && seen.again != 0) warned_at = static_cast<int>(i);
    }
    check(seen.back == 0 && seen.again == 1 && warned_at == 21, "the first return to the frequent caller's times is the one Warning: " + std::to_string(seen.back) + " " + std::to_string(seen.again) + " at " + std::to_string(warned_at));
    api.net_world_destroy(world);
    check(seen.counted == 1 && seen.count.find(" 3 further") != std::string::npos, "its later step backs are named once at the last world's end: " + seen.count);
}

JAGE_TEST(hosting, test_cases_shorter_than_the_window_that_start_again_are_no_second_stepper) {
    const NetClockGuard guard;
    ClockLines seen;
    listen_clock_lines(seen);
    const JageApi& api = jage::scripting::api();
    JageSim* world = api.net_world_create(1, "clock", 5, 0);
    check(world != nullptr, "a networked world to end");
    constexpr std::int64_t kStep = 1'000'000'000 / 30;
    // three cases of four times each, every one from its own first step
    for (int c = 0; c < 3; ++c)
        for (std::int64_t i = 1; i <= 4; ++i) api.net_update(i * kStep);
    check(seen.again == 0 && seen.back == 1, "the first start again is the Info line and none is a Warning: " + std::to_string(seen.back) + " " + std::to_string(seen.again));
    api.net_world_destroy(world);
    check(seen.again == 0 && seen.unsaid == 1 && seen.count.find(" 1 further") != std::string::npos, "the second start again is named at the last world's end: " + seen.count);
}

namespace {
constexpr std::int64_t kFrame = 1'000'000'000 / 60;

// A LAN server with one joined client on a stepped clock; `type` is the player prefab's ghost type on the server.
LocalHostOptions rig_options(std::int64_t& now, std::uint64_t& type) {
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&now] { return now; };
    o.setup = [&type](Session& s) {
        hosted_pair(s);
        if (s.server() == nullptr) return;
        ecs::Query q(s.world(), ecs::QueryDesc{{ecs::type_id<NetGhostPrefab>()}, {}, {}, {}, true});
        q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) type = v.get_read<NetGhostPrefab>()[0].type; });
    };
    return o;
}

struct Rig {
    std::int64_t now = 0;
    std::uint64_t type = 0;
    LocalHost local;
    Rig() : local(rig_options(now, type)) {}
    void run(int frames) {
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            local.update(now);
        }
    }
    // Frames until the test of the client's smoothed round trip holds, at most `limit`.
    template <typename F> bool run_until(F test, int limit) {
        for (int i = 0; i < limit; ++i) {
            run(1);
            if (test(client().client()->stats().rtt_ms)) return true;
        }
        return false;
    }
    Session& client() { return local.client(0); }
    void scale(double s) {
        (void)local.server().simulation().set_time_scale(s);
        (void)client().simulation().set_time_scale(s);
    }
    void link(double latency_ms) {
        net::SimProfile p;
        p.latency_ms = latency_ms;
        check(local.set_profile(0, p, p), "the link gets a profile");
    }
    std::vector<ecs::Entity> ghosts() {
        std::vector<ecs::Entity> out;
        ecs::Query q(client().world(), ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { for (std::uint32_t i = 0; i < v.count; ++i) out.push_back(v.entities()[i]); });
        return out;
    }
    std::uint32_t capacity(ecs::Entity e) { return client().client()->ghost_info(e).capacity; }
};
}  // namespace

// A ghost keeps the keyframe age plus the round trip in ticks of the scaled clock, also when the round trip or the scale rose after it spawned.
JAGE_TEST(hosting, a_ghosts_history_holds_the_round_trip_in_scaled_ticks_whatever_rose_after_it_spawned) {
    Rig rig;
    rig.run(180);
    const std::vector<ecs::Entity> ghosts = rig.ghosts();
    check(ghosts.size() == 1 && rig.client().client()->ghost_info(ghosts[0]).ghost, "the client has a ghost");
    if (ghosts.empty()) return;
    const std::uint32_t at_spawn = rig.capacity(ghosts[0]);
    check(at_spawn >= 65 && at_spawn < 75, "on a LAN a ghost keeps the keyframe age and a few ticks");
    // twice the speed over a 300 ms round trip: 18 ticks of round trip at 30 Hz, where 9 were counted without the scale
    rig.scale(2);
    rig.link(150);
    rig.run(60 * 10);
    const ClientStats& st = rig.client().client()->stats();
    check(st.rtt_ms > 300, "the transport measures the slow link");
    const std::uint32_t grown = rig.capacity(ghosts[0]);
    std::printf("  history %u ticks at the spawn, %u at scale 2 over %.0f ms\n", at_spawn, grown, st.rtt_ms);
    check(grown >= 60 + 1 + 18 + 4, "the ghost's history grew to the round trip in scaled ticks");
    check(grown <= 60 + 1 + static_cast<std::uint32_t>(std::ceil(st.rtt_ms * 30 / 1000.0 * 2)) + 4 + 2, "and no further");
    check(st.stale == 0, "the client asked for no keyframe");
}

// The round trip term stops at the keyframe age: the server keyframes any baseline older than that, so a longer ring holds nothing more.
JAGE_TEST(hosting, a_ghosts_history_stays_bounded_whatever_the_time_scale) {
    Rig rig;
    rig.run(180);
    const std::vector<ecs::Entity> ghosts = rig.ghosts();
    check(ghosts.size() == 1, "the client has a ghost");
    if (ghosts.empty()) return;
    rig.scale(20);
    rig.link(150);
    rig.run(60 * 6);
    const ClientStats& st = rig.client().client()->stats();
    check(st.rtt_ms * 30 / 1000.0 * 20 > 100, "the round trip alone would ask for far more than the keyframe age at this scale");
    check(rig.capacity(ghosts[0]) == 2 * 60 + 5, "the history holds the keyframe age twice and a few ticks");
    check(st.stale == 0, "the client asked for no keyframe");
}

// The size every ghost grows to follows the round trip of the moment, also for a ghost that spawned after an earlier spike asked for more.
JAGE_TEST(hosting, a_ghost_that_spawned_after_a_round_trip_spike_grows_with_the_next_rise) {
    Rig rig;
    rig.run(180);
    const std::vector<ecs::Entity> first = rig.ghosts();
    check(first.size() == 1 && rig.type != 0, "the client has a ghost and the server knows its type");
    if (first.empty()) return;
    rig.link(300);
    check(rig.run_until([](double rtt) { return rtt > 550; }, 60 * 30), "the round trip spikes to 600 ms");
    rig.run(60);
    const std::uint32_t spike = rig.capacity(first[0]);
    check(spike >= 60 + 1 + 17 + 4, "the first ghost grows to the spike");
    rig.link(0);
    check(rig.run_until([](double rtt) { return rtt < 40; }, 60 * 60), "the round trip falls back to the LAN's");
    (void)rig.local.server().server()->spawn(rig.type);
    rig.run(120);
    const std::vector<ecs::Entity> both = rig.ghosts();
    check(both.size() == 2, "a second ghost spawned");
    if (both.size() != 2) return;
    const ecs::Entity second = both[0] == first[0] ? both[1] : both[0];
    check(rig.capacity(second) < 70, "it spawned with the LAN's size");
    rig.link(200);
    check(rig.run_until([](double rtt) { return rtt > 390; }, 60 * 30), "the round trip rises to 400 ms, below the spike");
    rig.run(60);
    std::printf("  spike %u ticks, the second ghost %u after the rise over %.0f ms\n", spike, rig.capacity(second), rig.client().client()->stats().rtt_ms);
    check(rig.capacity(second) >= 60 + 1 + 12 + 4, "the second ghost grew to it though the spike asked for more");
}

// A server that falls silent (killed, no disconnect sent): after the transport's timeout the client's connection is in no game.
JAGE_TEST(hosting, a_client_whose_server_falls_silent_leaves_the_game_at_the_timeout) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    for (int f = 0; f < 120; ++f) host.update(now += kFrame);
    Session& client = host.client(0);
    ecs::World& cw = client.world();
    const ecs::Entity conn = client.client()->connection();
    check(cw.get_read<NetConnection>(conn)->state == NetLinkState::Connected && cw.has<NetInGame>(conn), "connected and in game");
    int frames = 0;
    for (; frames < 60 * 15 && cw.get_read<NetConnection>(conn)->state == NetLinkState::Connected; ++frames) client.update(now += kFrame);
    std::printf("  the client saw the silence after %.2f s\n", frames / 60.0);
    check(cw.get_read<NetConnection>(conn)->state == NetLinkState::Disconnected, "the transport's timeout closes the connection");
    client.update(now += kFrame);
    check(!cw.has<NetInGame>(conn), "and the connection is in no game");
}

// A client whose server has no command of it yet holds its command lead at the target: the slack the server reports then says nothing.
JAGE_TEST(hosting, a_client_without_commands_holds_its_command_lead) {
    Rig rig;
    rig.link(50);
    rig.run(60 * 10);
    const ClientStats& st = rig.client().client()->stats();
    std::printf("  lead %.2f ticks after 10 s without a command, %.2f of it the placement (target %.1f)\n", st.lead_ticks, st.clock_placement_ticks,
                static_cast<double>(rig.client().client()->config().target_command_slack));
    check(std::fabs(st.lead_ticks - st.clock_placement_ticks - static_cast<double>(rig.client().client()->config().target_command_slack)) < 1e-9, "the lead stays at the target");
}

// Snapshots taken on frames without a step belong to the old connection: a switch to another server drops them.
JAGE_TEST(hosting, a_switch_drops_what_the_old_connection_delivered_on_frames_without_a_step) {
    Rig rig;
    rig.run(180);
    check(rig.ghosts().size() == 1, "the client has the server's ghost");
    // a keyframe goes out every 2 s: the frames hold one, which needs no baseline the switch forgot
    for (int f = 0; f < 150; ++f) {
        rig.now += kFrame;
        rig.local.server().update(rig.now);
        rig.client().client()->take_arrivals();
    }
    SessionOptions so;
    so.role = NetRole::Server;
    so.clock = [&rig] { return rig.now; };
    Session empty(so);
    std::string error;
    check(empty.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "a second server without ghosts listens");
    const net::Address at = empty.listen_address();
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    net::TokenRequest req;
    req.client_id = 300;
    req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
    req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;
    req.servers = std::span<const net::Address>(&at, 1);
    req.key_id = kLocalKeyId;
    check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
    check(rig.client().switch_server(token, error), "the client switches to it");
    const ecs::Entity conn = rig.client().client()->connection();
    const auto on_second = [&] { return rig.client().client()->synchronised() && rig.client().world().get_read<NetConnection>(conn)->state == NetLinkState::Connected; };
    const bool switched = jage::test::step_real_until(rig.now, [&](std::int64_t at) { empty.update(at); rig.client().update(at); }, on_second);
    int settled = 0;
    for (int f = 0; switched && f < 60; ++f) {
        rig.now += kFrame;
        empty.update(rig.now);
        rig.client().update(rig.now);
        settled += on_second() ? 1 : 0;
        jage::platform::sleep_ns(1'000'000);
    }
    std::printf("  %zu ghosts a second after the switch settled\n", rig.ghosts().size());
    check(switched && settled == 60, "the client settles on the second server and stays a second");
    check(rig.ghosts().empty(), "no snapshot of the old server spawns its ghost on the new connection");
}

// The snapshot jitter is kept in ticks of the unscaled clock and applied in ticks of the scaled one: the same link measures the same real-time jitter at scale 2 as at scale 1.
JAGE_TEST(hosting, the_jitter_a_client_allows_for_follows_the_time_scale_at_once) {
    Rig rig;
    rig.run(180);
    net::SimProfile shaky;
    shaky.latency_ms = 20;
    shaky.jitter_ms = 40;
    check(rig.local.set_profile(0, shaky, shaky), "the link gets a jitter");
    // the estimate moves with each arrival: its mean over the second half of each window, not one sample of it
    auto mean_jitter = [&rig] {
        rig.run(60 * 10);
        double sum = 0;
        for (int f = 0; f < 60 * 10; ++f, rig.run(1)) sum += rig.client().client()->stats().jitter_ticks;
        return sum / (60 * 10);
    };
    const double at_one = mean_jitter();
    rig.scale(2);
    const double at_two = mean_jitter();
    std::printf("  jitter %.3f ticks at scale 1, %.3f at scale 2: %.3f of the first when divided by the scale\n", at_one, at_two, at_two / 2 / at_one);
    check(at_one > 0.2, "the jitter at the time scale 1 is measured");
    // arrivals are timed on the frame they came in, so the client's stepping (at scale 1 every other frame) does not enter the measure
    // the band: the same link gives a ratio of 1; 20 percent covers a 10 s window's sample of a random jitter
    check(at_two / 2 > 0.8 * at_one && at_two / 2 < 1.2 * at_one, "at scale 2 the same link measures the same jitter in real time, twice the ticks");
    // no snapshot arrives from here on, so the measure stands still and only the scale moves it
    net::SimProfile cut;
    cut.loss = 1.0;
    check(rig.local.set_profile(0, cut, cut), "the link drops everything");
    rig.run(30);
    const double held = rig.client().client()->stats().jitter_ticks;
    rig.scale(0.5);
    rig.run(60);
    check(std::fabs(rig.client().client()->stats().jitter_ticks - 0.25 * held) < 1e-9, "at a quarter of the time scale it is a quarter of the ticks");
    rig.scale(1);
    rig.run(60);
    check(std::fabs(rig.client().client()->stats().jitter_ticks - 0.5 * held) < 1e-9, "at the time scale 1 it is half of the ticks at scale 2");
}

JAGE_TEST(disconnect, game_code_reaches_joined_client) {
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 1;
    options.clock = [&] { return now; };
    options.setup = hosted_pair;
    LocalHost local(options);
    for (int i = 0; i < 120; ++i) local.update(now += 1'000'000'000 / 30);
    ecs::World& server = local.server().world();
    ecs::Query connections(server, ecs::QueryDesc{{ecs::type_id<NetConnection>()}, {}, {}, {}, false});
    ecs::Entity connection{};
    connections.each_chunk([&](ecs::ChunkView& view) { if (view.count != 0) connection = view.entities()[0]; });
    check(server.alive(connection), "the host has a connection to close");
    if (!server.alive(connection)) return;
    server.add(connection, ecs::type_id<NetDisconnectRequest>());
    server.get<NetDisconnectRequest>(connection)->game_code = 0xf123;
    Session& client = local.client(0);
    const ecs::Entity remote = client.client()->connection();
    for (int i = 0; i < 60 && client.client()->transport().state() != net::ClientState::Disconnected; ++i)
        local.update(now += 1'000'000'000 / 30);
    const NetConnection* closed = client.world().get_read<NetConnection>(remote);
    check(closed != nullptr && closed->state == NetLinkState::Disconnected && closed->game_code == 0xf123, "the generated connection surface retains the host's full 16-bit code");
}

JAGE_TEST(disconnect, a_closed_connection_leaves_the_connection_queries_in_its_closing_step) {
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 1;
    options.clock = [&] { return now; };
    options.setup = hosted_pair;
    LocalHost local(options);
    for (int i = 0; i < 120; ++i) local.update(now += 1'000'000'000 / 30);
    ecs::World& server = local.server().world();
    ecs::Query ids(server, ecs::QueryDesc{{ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
    ecs::Query in_game(server, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetInGame>()}, {}, {}, {}, false});
    ecs::Query all(server, ecs::QueryDesc{{ecs::type_id<NetConnection>()}, {}, {}, {}, false});
    ecs::Entity connection{};
    all.each_chunk([&](ecs::ChunkView& view) { if (view.count != 0) connection = view.entities()[0]; });
    check(server.alive(connection) && ids.entity_count() == 1 && in_game.entity_count() == 1, "the host has one connection in game, listed by its id");
    if (!server.alive(connection)) return;
    const std::int32_t id = server.get_read<NetConnectionId>(connection)->value;
    server.add(connection, ecs::type_id<NetDisconnectRequest>());
    for (int i = 0; i < 10 && server.get_read<NetConnection>(connection)->state != NetLinkState::Disconnected; ++i) local.update(now += 1'000'000'000 / 30);
    check(server.alive(connection) && server.get_read<NetConnection>(connection)->state == NetLinkState::Disconnected, "the closed connection's entity is there for its closing step");
    if (!server.alive(connection)) return;
    check(server.get_read<NetConnection>(connection)->reason == NetDisconnectReason::Requested, "its NetConnection keeps the reason it closed for");
    bool told = false;
    for (const NetConnectionEvent& e : local.server().server()->connection_events())
        told = told || (e.connection == connection && e.id == id && e.state == NetLinkState::Disconnected && e.reason == NetDisconnectReason::Requested);
    check(told, "the closing step's connection event carries the closed connection's id");
    check(ids.entity_count() == 0, "a query over NetConnectionId no longer lists the closed connection");
    check(in_game.entity_count() == 0 && !server.has<NetInGame>(connection), "the closed connection is out of game");
    check(server.get_read<NetConnectionId>(connection) != nullptr && server.get_read<NetConnectionId>(connection)->value == id, "a direct read still gives its id");
    local.update(now += 1'000'000'000 / 30);
    check(!server.alive(connection), "the next receive destroys it");
}

namespace {
// A test's system: a function of the world and the step, alive as long as the session.
struct Hook {
    std::function<void(ecs::World&, std::uint64_t)> fn;
};
void add_hook(Session& s, std::string_view name, std::function<void(ecs::World&, std::uint64_t)> fn) {
    auto h = std::make_shared<Hook>();
    h->fn = std::move(fn);
    jage::sim::System sys;
    sys.name = name;
    sys.subsystem = "net";
    sys.group = jage::sim::Group::Simulation;
    sys.main = [](ecs::World& w, const jage::sim::Tick& t, void* user) { static_cast<Hook*>(user)->fn(w, t.step); };
    sys.user = h.get();
    (void)s.simulation().add(std::move(sys));
    s.attach(h);
}

// The sender's command target is a live body the default admission named for its connection.
bool sender_has_its_body(ecs::World& w, ecs::Entity connection) {
    const NetCommandTarget* t = w.get_read<NetCommandTarget>(connection);
    const NetConnection* nc = w.get_read<NetConnection>(connection);
    if (t == nullptr || nc == nullptr || t->target.id == 0) return false;
    const ecs::Entity body = ecs::Entity::from_id(t->target.id);
    const NetActor* a = w.alive(body) ? w.get_read<NetActor>(body) : nullptr;
    return a != nullptr && jage::schema::intern_text(a->id) == "player-" + std::to_string(nc->client_id);
}

// A game's own admission: it takes every request at once and decides `after` steps later (0: never), approving or refusing.
struct GameAdmission {
    std::uint64_t after = 5;
    bool approve = true;
    std::uint16_t code = 0;
    std::uint64_t decided = 0;  // the step of the last decision
    std::vector<std::pair<ecs::Entity, std::uint64_t>> open;
    std::vector<std::uint32_t> flags;  // the ticket flags of each request it took
};
void add_game_admission(Session& s, GameAdmission& a) {
    auto requests = std::make_shared<ecs::Query>(s.world(), ecs::QueryDesc{{ecs::type_id<NetAdmission>(), ecs::type_id<NetEventSource>()}, {}, {}, {}, false});
    s.attach(requests);
    add_hook(s, "hosting.test.admission", [&a, requests](ecs::World& w, std::uint64_t step) {
        std::vector<ecs::Entity> taken;
        requests->each_chunk([&](ecs::ChunkView& v) {
            for (std::uint32_t i = 0; i < v.count; ++i) {
                a.open.emplace_back(ecs::Entity::from_id(v.get_read<NetEventSource>()[i].connection.id), step);
                a.flags.push_back(v.get_read<NetAdmission>()[i].ticket.flags);
                taken.push_back(v.entities()[i]);
            }
        });
        for (const ecs::Entity e : taken) w.destroy(e);
        if (a.after == 0) return;
        std::erase_if(a.open, [&](const std::pair<ecs::Entity, std::uint64_t>& o) {
            if (step < o.second + a.after) return false;
            if (!w.alive(o.first)) return true;
            if (a.approve) {
                w.add(o.first, ecs::type_id<NetApproved>());
            } else {
                w.add(o.first, ecs::type_id<NetDisconnectRequest>());
                w.get<NetDisconnectRequest>(o.first)->game_code = a.code;
            }
            a.decided = step;
            return true;
        });
    });
}

// One event the server's game read: the step, its type and its number.
struct Read {
    std::uint64_t step = 0, type = 0;
    std::uint32_t n = 0;
};
void add_reader(Session& s, std::vector<Read>& out) {
    auto flags = std::make_shared<ecs::Query>(s.world(), ecs::QueryDesc{{ecs::type_id<HoldFlag>(), ecs::type_id<NetEventSource>()}, {}, {}, {}, false});
    s.attach(flags);
    Session* server = &s;
    add_hook(s, "hosting.test.reader", [&out, flags, server](ecs::World& w, std::uint64_t step) {
        for (const ReceivedEvent& e : server->server()->received()) {
            std::uint32_t n = 0;
            if (e.value.size() >= sizeof n) std::memcpy(&n, e.value.data(), sizeof n);
            out.push_back(Read{step, e.type, n});
        }
        std::vector<ecs::Entity> done;
        flags->each_chunk([&](ecs::ChunkView& v) {
            for (std::uint32_t i = 0; i < v.count; ++i) {
                out.push_back(Read{step, ecs::type_id<HoldFlag>(), v.get_read<HoldFlag>()[i].n});
                done.push_back(v.entities()[i]);
            }
        });
        for (const ecs::Entity e : done) w.destroy(e);
    });
}

// A client's system that calls `send` in each step it is in game.
void add_sender(Session& s, std::function<void(Session&, std::uint64_t)> send) {
    Session* client = &s;
    add_hook(s, "hosting.test.sender", [client, send = std::move(send)](ecs::World& w, std::uint64_t step) {
        const ecs::Entity c = client->client()->connection();
        if (w.alive(c) && w.has<NetInGame>(c)) send(*client, step);
    });
}

constexpr std::int64_t kStep30 = 1'000'000'000 / 30;
constexpr std::uint32_t kTyped = 253;  // with an event component, two under the held bound of 256
}  // namespace

// The ticket's case: an event the client sends in the step it is first in game is read by the server's game with the body as the sender's command target.
JAGE_TEST(hosting, an_event_sent_in_the_step_a_client_is_in_game_finds_its_senders_body) {
    std::int64_t now = 0;
    std::vector<Read> read;
    std::vector<bool> with_body;
    std::uint64_t sent = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) {
        hosted_pair(s);
        if (s.server() != nullptr) {
            Session* server = &s;
            add_hook(s, "hosting.test.body", [&with_body, server](ecs::World& w, std::uint64_t) {
                for (const ReceivedEvent& e : server->server()->received())
                    if (e.type == ecs::type_id<HoldHail>()) with_body.push_back(sender_has_its_body(w, e.connection));
            });
            add_reader(s, read);
        } else {
            add_sender(s, [&sent](Session& c, std::uint64_t step) { if (sent == 0 && c.client()->send(HoldHail{1})) sent = step; });
        }
    };
    LocalHost local(o);
    for (int i = 0; i < 120 && with_body.empty(); ++i) local.update(now += kStep30);
    check(sent != 0 && with_body.size() == 1 && read.size() == 1, "the client sent its event in its first step in game and the server's game read it once");
    check(!with_body.empty() && with_body[0], "in the step the game reads it, the sender's command target is its body, player-<client id>");
}

// 253 typed events of two types and an event component, sent before a game's admission decides: all in the step after the approval, in order.
JAGE_TEST(hosting, held_events_keep_their_order_and_arrive_the_step_after_the_admission) {
    register_event_component(ecs::type_id<HoldFlag>(), kRouteToServer);
    std::int64_t now = 0;
    std::vector<Read> read;
    GameAdmission admission;
    std::uint64_t held_then = 0, released_then = 0;
    std::vector<std::pair<std::uint64_t, double>> receive_ns;  // each step's receive
    bool sent = false;
    LocalHostOptions o;
    o.clients = 1;
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) {
        hosted_pair(s);
        if (s.server() != nullptr) {
            add_reader(s, read);
            add_game_admission(s, admission);
            Session* server = &s;
            add_hook(s, "hosting.test.stats", [&, server](ecs::World&, std::uint64_t step) {
                receive_ns.emplace_back(step, server->server()->stats().receive_ns);
                if (step != admission.decided) return;
                held_then = server->server()->stats().events_held;
                released_then = server->server()->stats().events_released;
            });
        } else {
            // the second event is the other type
            add_sender(s, [&sent](Session& c, std::uint64_t) {
                if (sent) return;
                sent = true;
                for (std::uint32_t n = 1; n <= kTyped; ++n) sent = sent && (n == 2 ? c.client()->send(HoldCall{n}) : c.client()->send(HoldHail{n}));
                const ecs::Entity flag = c.world().create<HoldFlag, NetEventTarget>();
                c.world().get<HoldFlag>(flag)->n = kTyped + 1;
            });
        }
    };
    LocalHost local(o);
    for (int i = 0; i < 120 && read.size() < kTyped + 1; ++i) local.update(now += kStep30);
    const ServerStats& stats = local.server().server()->stats();
    check(sent && admission.decided != 0 && read.size() == kTyped + 1, "the game approved and read every event: " + std::to_string(read.size()));
    if (read.size() != kTyped + 1) return;
    bool next_step = true, ordered = true;
    for (const Read& r : read) next_step = next_step && r.step == admission.decided + 1;
    for (std::uint32_t i = 0; i < kTyped; ++i) ordered = ordered && read[i].n == i + 1 && read[i].type == (i == 1 ? ecs::type_id<HoldCall>() : ecs::type_id<HoldHail>());
    check(next_step, "every event reaches the game in the step after the approval");
    check(ordered, "the typed events keep their sending order across the two types");
    check(read[kTyped].type == ecs::type_id<HoldFlag>() && read[kTyped].n == kTyped + 1, "the event component arrives as its entity in the same step");
    check(held_then == kTyped + 1 && released_then == 0 && stats.events_released == kTyped + 1 && stats.events_dropped == 0, "all held at the approval, all released after it");
    std::vector<double> plain;
    double release = 0;
    for (const auto& [step, ns] : receive_ns) {
        if (step == admission.decided + 1) release = ns;
        else if (step + 10 >= admission.decided && step < admission.decided) plain.push_back(ns);
    }
    std::sort(plain.begin(), plain.end());
    if (!plain.empty())
        std::printf("held events: %u released in a receive of %.1f us, a receive without a release %.1f us (median of %zu steps)\n", kTyped + 1, release / 1e3, plain[plain.size() / 2] / 1e3, plain.size());
}

// A game that refuses before it approves: none of the connection's events reaches it, the drop is counted and the client reads the game's code.
JAGE_TEST(hosting, a_connection_refused_before_its_admission_delivers_none_of_its_events) {
    std::int64_t now = 0;
    std::vector<Read> read;
    GameAdmission admission;
    admission.approve = false;
    admission.code = 0x2a1;
    std::uint32_t sent = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) {
        hosted_pair(s);
        if (s.server() != nullptr) {
            add_reader(s, read);
            add_game_admission(s, admission);
        } else {
            add_sender(s, [&sent](Session& c, std::uint64_t) { sent += c.client()->send(HoldHail{sent + 1}) ? 1u : 0u; });
        }
    };
    LocalHost local(o);
    Session& client = local.client(0);
    for (int i = 0; i < 120 && client.client()->transport().state() != net::ClientState::Disconnected; ++i) local.update(now += kStep30);
    for (int i = 0; i < 10; ++i) local.update(now += kStep30);
    const ServerStats& stats = local.server().server()->stats();
    const NetConnection* closed = client.world().get_read<NetConnection>(client.client()->connection());
    check(admission.decided != 0 && sent >= 5, "the game refused a connection that sent an event in each step");
    check(read.empty(), "no event of the refused connection reached the game: " + std::to_string(read.size()));
    check(stats.events_held > 0 && stats.events_dropped == stats.events_held && stats.events_released == 0, "what it held is counted as dropped, nothing released");
    check(closed != nullptr && closed->state == NetLinkState::Disconnected && closed->game_code == 0x2a1, "the client reads the game's code");
}

// A client that sends every step while it waits: past 256 held events or 64 KiB the rest is dropped and counted, the connection stays, the held ones arrive after the approval.
JAGE_TEST(hosting, a_client_that_sends_past_the_hold_before_its_admission_keeps_its_connection_and_its_first_events) {
    std::int64_t now = 0;
    std::vector<Read> read;
    GameAdmission admission;
    admission.after = 10;
    std::uint32_t hails = 0, bulks = 0, client_index = 0;
    LocalHostOptions o;
    o.clients = 2;
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) {
        hosted_pair(s);
        if (s.server() != nullptr) {
            add_reader(s, read);
            add_game_admission(s, admission);
        } else if (client_index++ == 0) {
            // 50 a step under the per-tick bound, 400 in all
            add_sender(s, [&hails](Session& c, std::uint64_t) {
                for (int i = 0; i < 50 && hails < 400; ++i) hails += c.client()->send(HoldHail{hails + 1}) ? 1u : 0u;
            });
        } else {
            // 33 events of 2 KiB: 66 KiB of values
            add_sender(s, [&bulks](Session& c, std::uint64_t) {
                for (int i = 0; i < 8 && bulks < 33; ++i) bulks += c.client()->send(HoldBulk{}) ? 1u : 0u;
            });
        }
    };
    LocalHost local(o);
    auto closed = [&](std::size_t i) { return local.client(i).client()->transport().state() == net::ClientState::Disconnected; };
    for (int i = 0; i < 120 && hails < 400; ++i) local.update(now += kStep30);
    for (int i = 0; i < 30; ++i) local.update(now += kStep30);
    const ServerStats& stats = local.server().server()->stats();
    check(hails == 400 && bulks == 33 && admission.decided != 0, "both clients sent past the hold, and the game approved both");
    check(!closed(0) && !closed(1), "neither client is closed");
    std::vector<std::uint32_t> got;
    std::uint32_t bulk_read = 0;
    for (const Read& r : read) {
        if (r.type == ecs::type_id<HoldHail>()) got.push_back(r.n);
        if (r.type == ecs::type_id<HoldBulk>()) ++bulk_read;
    }
    bool first_in_order = got.size() >= 256;
    for (std::uint32_t i = 0; first_in_order && i < 256; ++i) first_in_order = got[i] == i + 1;
    check(first_in_order, "the first 256 events the count client sent reach the game in order: " + std::to_string(got.size()));
    check(stats.held_overflow_dropped > 0 && got.size() + bulk_read + stats.held_overflow_dropped == 400 + 33, "every event is read or counted as dropped past the hold: " + std::to_string(stats.held_overflow_dropped));
    check(bulk_read == 32 && stats.held_bytes_max <= 65536 && stats.held_bytes_max >= 64512, "the bytes client gets 32 of 2 KiB released, and no connection held more than 64 KiB: " + std::to_string(stats.held_bytes_max));
    check(stats.held_overflow_closed == 0 && stats.events_released == 256 + 32, "nothing is closed, and exactly the held events are released");
}

// A held event component whose type has no program left at the release is counted dropped, never released.
JAGE_TEST(hosting, a_held_event_component_without_a_program_at_the_release_is_dropped) {
    register_event_component(ecs::type_id<HoldGone>(), kRouteToServer);
    std::int64_t now = 0;
    GameAdmission admission;
    bool sent = false, emptied = false;
    LocalHostOptions o;
    o.clients = 1;
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) {
        hosted_pair(s);
        if (s.server() != nullptr) {
            add_game_admission(s, admission);
            Session* server = &s;
            add_hook(s, "hosting.test.empty", [&emptied, server](ecs::World&, std::uint64_t) {
                if (emptied || server->server()->stats().events_held == 0) return;
                jage::schema::Type t = *jage::schema::find_type("HoldGone");
                t.fields.clear();
                jage::schema::register_type(std::move(t));
                emptied = true;
            });
        } else {
            add_sender(s, [&sent](Session& c, std::uint64_t) {
                if (sent) return;
                sent = true;
                const ecs::Entity e = c.world().create<HoldGone, NetEventTarget>();
                c.world().get<HoldGone>(e)->n = 7;
            });
        }
    };
    LocalHost local(o);
    for (int i = 0; i < 120 && (admission.decided == 0 || i < 60); ++i) local.update(now += kStep30);
    const ServerStats& stats = local.server().server()->stats();
    ecs::Query gone(local.server().world(), ecs::QueryDesc{{ecs::type_id<HoldGone>()}, {}, {}, {}, false});
    check(sent && emptied && admission.decided != 0 && stats.events_held == 1, "the event component was held and its type lost its program before the approval");
    check(stats.events_released == 0 && stats.events_dropped == 1 && gone.entity_count() == 0, "the release counts it dropped and creates nothing: released " + std::to_string(stats.events_released));
}

// A client that sends more admission events than HeldLimits::admission_events (64 here) before its admission is decided is closed as a protocol violation.
JAGE_TEST(hosting, a_client_past_the_bound_on_admission_events_is_closed) {
    std::int64_t now = 0;
    std::vector<Read> read;
    GameAdmission admission;
    admission.after = 0;
    std::uint32_t starts = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) {
        hosted_pair(s);
        if (s.server() != nullptr) {
            add_reader(s, read);
            add_game_admission(s, admission);
        } else {
            add_sender(s, [&starts](Session& c, std::uint64_t) {
                for (int i = 0; i < 20 && starts < 65; ++i) starts += c.client()->send(HoldStart{starts + 1}) ? 1u : 0u;
            });
        }
    };
    LocalHost local(o);
    HeldLimits limits;
    limits.admission_events = 64;
    local.server().server()->set_held_limits(limits);
    auto closed = [&] { return local.client(0).client()->transport().state() == net::ClientState::Disconnected; };
    for (int i = 0; i < 300 && !closed(); ++i) local.update(now += kStep30);
    const ServerStats& stats = local.server().server()->stats();
    check(starts == 65, "the client sent 65 admission events");
    check(closed() && local.client(0).client()->transport().last_reason() == net::DisconnectReason::ProtocolError, "it is closed as a protocol violation");
    check(read.size() == 64 && stats.held_overflow_closed == 1 && stats.events_held == 0, "the game read 64 of them unheld, and the close is counted: " + std::to_string(read.size()));
}

namespace {
// Steps the server and the client on the real clock until `done` holds or the network budget runs out: the caller's clock moves by the time that passed.
bool step_until(Session& server, Session& client, std::int64_t& now, const std::function<bool()>& done) {
    return jage::test::step_real_until(now, [&](std::int64_t at) { server.update(at); client.update(at); }, done);
}

// What a client system of the simulation group read of the connection events, HoldNotice events and HoldMark entities in the steps it ran.
struct SeenEvents {
    Session* client = nullptr;
    int steps = 0;
    std::string order;  // D for each Disconnected, C Connecting, S Standing, R Resumed, in the order the steps listed them
    std::vector<std::string> per_step;  // each step's own D/C events, indexed by step - 1
    NetDisconnectReason reason = NetDisconnectReason::None;
    std::uint16_t code = 0;
    NetConnection connection{};  // the connection in the step that listed the Disconnected
    int close_step = 0, notices = 0, notice_step = 0, mark_steps = 0, mark_step = 0;
    bool notice_earlier = false, mark_from_connection = false, mark_ship_live = false;
    std::uint32_t mark = 0;
};

void view_events(ecs::World& w, const jage::sim::Tick&, void* user) {
    SeenEvents& s = *static_cast<SeenEvents*>(user);
    ++s.steps;
    std::string step_order;
    for (const NetConnectionEvent& e : s.client->client()->connection_events()) {
        if (e.state == NetLinkState::Connecting) {
            s.order += 'C';
            step_order += 'C';
        }
        if (e.state == NetLinkState::Standing) s.order += 'S';
        if (e.state == NetLinkState::Resumed) s.order += 'R';
        if (e.state != NetLinkState::Disconnected) continue;
        s.order += 'D';
        step_order += 'D';
        s.close_step = s.steps;
        s.reason = e.reason;
        s.code = e.game_code;
        if (const NetConnection* nc = w.get_read<NetConnection>(e.connection)) s.connection = *nc;
    }
    s.per_step.push_back(std::move(step_order));
    for (const ReceivedEvent& e : s.client->client()->received()) {
        if (e.type != ecs::type_id<HoldNotice>()) continue;
        ++s.notices;
        s.notice_step = s.steps;
        s.notice_earlier = e.earlier_connection;
    }
    ecs::Query marks(w, ecs::QueryDesc{{ecs::type_id<HoldMark>(), ecs::type_id<NetEventSource>()}, {}, {}, {}, false});
    bool any = false;
    marks.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i) {
            any = true;
            s.mark = v.get_read<HoldMark>()[i].n;
            s.mark_from_connection = v.get_read<NetEventSource>()[i].connection.id == s.client->client()->connection().id();
            const std::uint64_t ship = v.get_read<HoldMark>()[i].ship.id;
            s.mark_ship_live = ship != 0 && w.alive(ecs::Entity::from_id(ship));
        }
    });
    if (!any) return;
    ++s.mark_steps;
    s.mark_step = s.steps;
}

// A Simulation-group system of the client that fills `seen`.
void watch_events(Session& client, SeenEvents& seen) {
    seen.client = &client;
    jage::sim::System view;
    view.name = "hosting.connection_events";
    view.main = &view_events;
    view.user = &seen;
    (void)client.simulation().add(std::move(view));
}
}  // namespace

// A client that closed its own connection joins again: the request it left on its connection entity does not close the new one.
JAGE_TEST(hosting, a_client_that_closed_itself_joins_again_and_stays_connected) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "rejoin";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    std::string error;
    check(client.connect_udp(token_for(at, 401), error), "the client connects");
    check(step_until_in_game(server, now, {&client}), "it is in game");
    ecs::World& cw = client.world();
    const ecs::Entity conn = client.client()->connection();
    cw.add(conn, ecs::type_id<NetDisconnectRequest>());
    check(step_until(server, client, now, [&] { return cw.get_read<NetConnection>(conn)->state == NetLinkState::Disconnected; }), "it closes itself");
    check(cw.get_read<NetConnection>(conn)->reason == NetDisconnectReason::Requested, "with its own reason");
    check(client.connect_udp(token_for(at, 402), error), "it connects again: " + error);
    const auto own_body = [&] { return count<NetOwnedLocally>(cw) != 0 || cw.get_read<NetConnection>(conn)->state == NetLinkState::Disconnected; };
    check(step_until(server, client, now, own_body), "its body arrives or the connection closes");
    check(cw.get_read<NetConnection>(conn)->state == NetLinkState::Connected && cw.has<NetInGame>(conn), "the new connection is connected and in game");
    check(count<NetOwnedLocally>(cw) == 1 && !cw.has<NetDisconnectRequest>(conn), "with its own body, and the old request is gone");
}

// A connect that failed in the transport alone, read by no receive yet: the next connect reads that close first, so both events reach the game.
JAGE_TEST(hosting, a_connect_after_a_failed_connect_not_read_yet_lists_its_disconnected_event_then_connecting) {
    std::int64_t now = 1'000'000'000;
    net::LoopbackHub hub;  // outlives the client's links
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    const net::Address nobody = net::Address::local(77);
    const auto token = [&](std::uint64_t id) {
        std::array<std::uint8_t, net::kConnectTokenBytes> t{};
        net::TokenRequest req;
        req.client_id = id;
        req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
        req.expire_seconds = 60;
        req.timeout_seconds = 1;
        req.servers = std::span<const net::Address>(&nobody, 1);
        req.key_id = kLocalKeyId;
        check(net::issue_connect_token(local_token_key(), req, t), "a token is issued");
        return t;
    };
    check(client.connect(token(501), std::make_unique<net::LoopbackLink>(hub, 78)), "the client connects to an address nobody serves");
    std::string why;
    const bool may = client.may_connect(why);
    check(!may && why == "its connection is still connecting", "a connect while the handshake runs is refused: " + why);
    check(!client.connect(token(502), std::make_unique<net::LoopbackLink>(hub, 79)), "and changes nothing");
    for (int f = 0; f < 240 && client.transport_client()->state() != net::ClientState::Disconnected; ++f) client.update_transport(now += kFrame);
    const ecs::Entity conn = client.client()->connection();
    check(client.transport_client()->state() == net::ClientState::Disconnected, "the transport gave up after the token's timeout");
    check(client.world().get_read<NetConnection>(conn)->state == NetLinkState::Connecting, "and no receive read it yet");
    const bool again = client.connect(token(503), std::make_unique<net::LoopbackLink>(hub, 80));
    check(again, "the next connect reads that close and connects");
    check(client.client()->connection_events().empty(), "nothing is listed before the next step");
    check(client.world().get_read<NetConnection>(conn)->state == NetLinkState::Connecting, "the connection reads Connecting");
    std::vector<NetConnectionEvent> listed;
    for (int f = 0; f < 240 && listed.empty(); ++f) {
        client.update(now += kFrame);
        listed.assign(client.client()->connection_events().begin(), client.client()->connection_events().end());
    }
    check(listed.size() >= 2 && listed[0].state == NetLinkState::Disconnected && listed[0].reason == NetDisconnectReason::ConnectFailed && listed[1].state == NetLinkState::Connecting,
          "the next step lists its Disconnected event with ConnectFailed, then Connecting: " + std::to_string(listed.size()) + " events");
}

// A client that closed itself joins again in the frame its transport finished the close, before any update read it.
JAGE_TEST(hosting, a_client_joins_again_in_the_frame_its_own_close_finished_and_loses_no_event) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "rejoin-unread";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    SeenEvents seen;
    watch_events(client, seen);
    std::string error;
    check(client.connect_udp(token_for(at, 421), error), "the client connects: " + error);
    check(step_until_in_game(server, now, {&client}), "it is in game");
    ecs::World& cw = client.world();
    const ecs::Entity conn = client.client()->connection();
    std::string why;
    const bool live = client.connect_udp(token_for(at, 422), why);
    check(!live && why == "its connection is still connected", "a connect while connected is refused: " + why);
    client.disconnect();
    const bool closing = client.connect_udp(token_for(at, 423), why);
    check(!closing && why == "its connection is still closing", "a connect while the close runs is refused: " + why);
    for (int f = 0; f < 240 && client.transport_client()->state() != net::ClientState::Disconnected; ++f) client.update_transport(now += kFrame);
    check(client.transport_client()->state() == net::ClientState::Disconnected && cw.get_read<NetConnection>(conn)->state == NetLinkState::Connected,
          "the transport finished the close and no update read it");
    seen.order.clear();
    const bool again = client.connect_udp(token_for(at, 424), error);
    check(again, "the connect in that frame reads the close and connects: " + error);
    for (const NetConnectionEvent& e : client.client()->connection_events())
        check(e.state != NetLinkState::Disconnected && e.state != NetLinkState::Connecting, "neither event is listed before the next step");
    check(step_until(server, client, now, [&] { return !seen.order.empty(); }), "a step lists the close");
    check(seen.order == "DC" && seen.reason == NetDisconnectReason::Requested, "a system of that step reads Disconnected with Requested, then Connecting: " + seen.order);
    check(step_until_in_game(server, now, {&client}), "the new connection is in game");
    check(seen.order == "DC", "each once: " + seen.order);
}

namespace {
// A client in game whose server sent a HoldNotice and a HoldMark, then closed it (unless !close); its transport alone read the close.
struct ClosedUnread {
    std::int64_t now = 0;
    std::unique_ptr<Session> server, client;
    net::Address at;
    SeenEvents seen;
    bool ready = false;
    explicit ClosedUnread(std::uint64_t first_id, bool close = true) {
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = "closed-unread";
        so.clock = [this] { return now; };
        server = std::make_unique<Session>(so);
        udp_server(*server, at);
        SessionOptions co;
        co.role = NetRole::Client;
        co.clock = [this] { return now; };
        client = std::make_unique<Session>(co);
        (void)player_prefab(*client);
        check(join(*client), "a client session joins");
        watch_events(*client, seen);
        register_event_component(ecs::type_id<HoldMark>(), kRouteToClients);
        std::string error;
        check(client->connect_udp(token_for(at, first_id), error), "the client connects: " + error);
        check(step_until_in_game(*server, now, {client.get()}), "it is in game");
        ecs::World& sw = server->world();
        ecs::Query connections(sw, ecs::QueryDesc{{ecs::type_id<NetConnection>()}, {}, {}, {}, false});
        ecs::Entity conn{};
        connections.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) conn = v.entities()[0]; });
        check(sw.alive(conn), "the server has the client's connection");
        if (!sw.alive(conn)) return;
        if (!close) {
            ready = true;
            seen = SeenEvents{};
            seen.client = client.get();
            return;
        }
        check(server->server()->send(HoldNotice{0x51}, conn, true), "the server sends a typed event");
        const ecs::Entity mark = sw.create<HoldMark, NetEventTarget>();
        sw.get<HoldMark>(mark)->n = 7;
        ecs::Query bodies(sw, ecs::QueryDesc{{ecs::type_id<NetActor>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        bodies.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) sw.get<HoldMark>(mark)->ship = jage::schema::EntityRef{v.entities()[0].id()}; });
        check(sw.get_read<HoldMark>(mark)->ship.id != 0, "the event component names the client's body on the server");
        sw.get<NetEventTarget>(mark)->connection.id = conn.id();
        for (int f = 0; f < 3; ++f) {
            server->update(now += kFrame);
            client->update_transport(now);
        }
        sw.add(conn, ecs::type_id<NetDisconnectRequest>());
        sw.get<NetDisconnectRequest>(conn)->game_code = 0x2b7;
        for (int f = 0; f < 600 && client->transport_client()->state() != net::ClientState::Disconnected; ++f) {
            server->update(now += kFrame);
            client->update_transport(now);
        }
        const ecs::Entity cc = client->client()->connection();
        ready = client->transport_client()->state() == net::ClientState::Disconnected && client->world().get_read<NetConnection>(cc)->state == NetLinkState::Connected;
        check(ready, "the client's transport finished the server's close and no update read it");
        seen = SeenEvents{};
        seen.client = client.get();
    }
};
}  // namespace

// A Join between steps after an unread close: the next step lists Disconnected with the server's game code, then Connecting, each once.
JAGE_TEST(hosting, a_join_between_steps_after_an_unread_close_lists_both_events_to_the_next_steps_systems_with_the_game_code) {
    ClosedUnread r(431);
    if (!r.ready) return;
    std::string error;
    const bool again = r.client->connect_udp(token_for(r.at, 432), error);
    check(again, "the client connects again: " + error);
    const ecs::Entity cc = r.client->client()->connection();
    for (const NetConnectionEvent& e : r.client->client()->connection_events())
        check(e.state == NetLinkState::Connected, "nothing of the Join is listed before the next step");
    check(r.client->world().get_read<NetConnection>(cc)->game_code == 0x2b7, "the connection keeps the close's game code through the rejoin");
    // the client steps alone: no welcome can arrive in the step that lists the events
    for (int f = 0; f < 240 && r.seen.steps == 0; ++f) r.client->update(r.now += kFrame);
    check(r.seen.steps != 0, "the client steps");
    check(r.seen.order == "DC", "a system of the next step reads Disconnected, then Connecting: " + r.seen.order);
    check(r.seen.reason == NetDisconnectReason::ClosedByPeer && r.seen.code == 0x2b7, "the event carries ClosedByPeer and the server's game code: " + std::to_string(r.seen.code));
    check(r.seen.connection.state == NetLinkState::Connecting && r.seen.connection.reason == NetDisconnectReason::ClosedByPeer && r.seen.connection.game_code == 0x2b7,
          "in that step the connection reads Connecting with the old close's reason and code: " + std::to_string(r.seen.connection.game_code));
    check(step_until_in_game(*r.server, r.now, {r.client.get()}), "the new connection is in game");
    check(r.seen.order == "DC", "every step after it lists neither again: " + r.seen.order);
    check(r.client->world().get_read<NetConnection>(cc)->game_code == 0, "the welcome clears the old close's game code");
}

// A switch after an unread close reads it first: the next step lists Disconnected, then Connecting; no stand-in, a rejoin.
JAGE_TEST(hosting, a_switch_after_an_unread_close_lists_its_disconnected_event_and_rejoins_without_stand_ins) {
    ClosedUnread r(441);
    if (!r.ready) return;
    std::string error;
    const bool switched = r.client->switch_server(token_for(r.at, 442), error);
    check(switched, "the switch connects: " + error);
    ecs::World& cw = r.client->world();
    check(count<NetStandIn>(cw) == 0, "no stand-in is made");
    check(!cw.has<NetInGame>(r.client->client()->connection()), "the connection is in no game before the welcome");
    for (int f = 0; f < 240 && r.seen.steps == 0; ++f) r.client->update(r.now += kFrame);
    check(r.seen.order == "DC" && r.seen.code == 0x2b7, "the next step lists the close's Disconnected with its game code, then Connecting: " + r.seen.order);
    check(step_until_in_game(*r.server, r.now, {r.client.get()}), "the new connection is in game");
    check(r.seen.order == "DC", "each once: " + r.seen.order);
}

// What the server sent before its close reaches the step that lists the Disconnected: the typed event and the event component, each once.
JAGE_TEST(hosting, a_join_between_steps_gives_the_closes_typed_event_and_event_component_to_the_next_steps_systems_once) {
    ClosedUnread r(461);
    if (!r.ready) return;
    std::string error;
    check(r.client->connect_udp(token_for(r.at, 462), error), "the client connects again: " + error);
    check(count<HoldMark>(r.client->world()) == 0, "no event component of the close is out before the next step");
    for (int f = 0; f < 240 && r.seen.steps == 0; ++f) r.client->update(r.now += kFrame);
    check(r.seen.order == "DC" && r.seen.close_step == 1, "the next step lists the close: " + r.seen.order);
    check(r.seen.notices == 1 && r.seen.notice_step == 1 && r.seen.notice_earlier,
          "a system of that step reads the typed event, marked as the earlier connection's: " + std::to_string(r.seen.notices));
    check(r.seen.mark_steps == 1 && r.seen.mark_step == 1 && r.seen.mark == 7 && r.seen.mark_from_connection,
          "and the event component with its value and source: " + std::to_string(r.seen.mark_steps) + " steps, value " + std::to_string(r.seen.mark));
    check(!r.seen.mark_ship_live, "its entity field names the old server's body, gone with the close, or nothing: never a live entity");
    check(step_until_in_game(*r.server, r.now, {r.client.get()}), "the new connection is in game");
    check(r.seen.notices == 1 && r.seen.mark_steps == 1 && count<HoldMark>(r.client->world()) == 0,
          "each once, and the entity is gone: " + std::to_string(r.seen.notices) + " " + std::to_string(r.seen.mark_steps));
}

// An event and the close behind it in an update without a step, and no Join: the next step reads the event as the connection's own.
JAGE_TEST(hosting, a_close_read_between_two_steps_leaves_the_event_before_it_unmarked_without_a_join) {
    ClosedUnread r(471, false);
    if (!r.ready) return;
    Session& client = *r.client;
    const ecs::Entity cc = client.client()->connection();
    client.update(r.now);
    const int steps = r.seen.steps;
    check(r.server->server()->send(HoldNotice{0x52}, r.server->server()->connections().front(), true), "the server sends a typed event");
    r.server->update(r.now);
    r.server->transport_server()->disconnect(client.transport_client()->client_index(), net::DisconnectReason::Requested, 0x2b8);
    const auto closed = [&] { return client.world().get_read<NetConnection>(cc)->state == NetLinkState::Disconnected; };
    for (const jage::test::HangDeadline wait; !closed() && wait.open();) {
        client.update(r.now);
        jage::platform::sleep_ns(1'000'000);
    }
    check(closed() && r.seen.steps == steps, "an update without a step reads the close: " + std::to_string(r.seen.steps - steps) + " steps");
    for (int f = 0; f < 240 && r.seen.steps == steps; ++f) client.update(r.now += kFrame);
    check(r.seen.order == "D" && r.seen.code == 0x2b8, "the next step lists the close: " + r.seen.order);
    check(r.seen.notices == 1 && !r.seen.notice_earlier,
          "and reads the event once, not marked as an earlier server's: " + std::to_string(r.seen.notices) + (r.seen.notice_earlier ? " marked" : ""));
}

namespace {
// A step system that, once `go` is set, lets the server's transport close the client and the client's transport finish it, then joins again.
struct InStepJoin {
    Session* server = nullptr;
    Session* client = nullptr;
    const SeenEvents* seen = nullptr;
    std::int64_t* now = nullptr;
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    bool go = false, done = false, closed = false, joined = false;
    int step = 0;  // the view's number of the step the join ran in
    std::string error;
    std::uint32_t burst = 0;  // typed events the server sends just before its close, which the Join reads
    bool held_kept = false;   // a span of the running step's received events taken before the Join pointed at the same list after it
    std::size_t held_size = 0;
};
void join_after_close(ecs::World&, const jage::sim::Tick&, void* user) {
    InStepJoin& j = *static_cast<InStepJoin*>(user);
    if (!j.go || j.done) return;
    j.done = true;
    j.step = j.seen->steps + 1;
    if (j.burst != 0) {
        ecs::World& sw = j.server->world();
        ecs::Query connections(sw, ecs::QueryDesc{{ecs::type_id<NetConnection>()}, {}, {}, {}, false});
        ecs::Entity conn{};
        connections.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) conn = v.entities()[0]; });
        for (std::uint32_t i = 0; i < j.burst; ++i) (void)j.server->server()->send(HoldNotice{i}, conn, true);
        for (int f = 0; f < 10; ++f) {
            j.server->update(*j.now += kFrame);
            j.client->update_transport(*j.now);
            jage::platform::sleep_ns(1'000'000);
        }
    }
    const std::span<const ReceivedEvent> held = j.client->client()->received();
    net::Server& ts = *j.server->transport_server();
    for (net::ClientIndex i = 0; i < 64; ++i)
        if (ts.connected(i)) ts.disconnect(i, std::uint16_t{0x2c1});
    for (const jage::test::HangDeadline wait; j.client->transport_client()->state() != net::ClientState::Disconnected && wait.open();) {
        j.server->update_transport(*j.now);
        j.client->update_transport(*j.now);
        jage::platform::sleep_ns(1'000'000);
    }
    j.closed = j.client->transport_client()->state() == net::ClientState::Disconnected;
    j.joined = j.client->connect_udp(j.token, j.error);
    const std::span<const ReceivedEvent> after = j.client->client()->received();
    j.held_size = held.size();
    j.held_kept = after.data() == held.data() && after.size() == held.size();
}
}  // namespace

// A step system joins in the step the close finished: the Join reads it, and its events reach the next step only, systems after the caller included.
JAGE_TEST(hosting, an_in_step_join_that_reads_a_close_lists_its_events_to_the_next_step_only) {
    ClosedUnread r(471, false);
    if (!r.ready) return;
    InStepJoin j;
    j.server = r.server.get();
    j.client = r.client.get();
    j.seen = &r.seen;
    j.now = &r.now;
    j.token = token_for(r.at, 472);
    jage::sim::System s;
    s.name = "hosting.join_after_close";
    s.order = -1;
    s.main = &join_after_close;
    s.user = &j;
    (void)r.client->simulation().add(std::move(s));
    j.go = true;
    for (int f = 0; f < 240 && !j.done; ++f) r.client->update(r.now += kFrame);
    check(j.closed && j.joined, "a step system sees the close finish and joins again: " + j.error);
    // one update may run multiple steps under load: check what the system after the join read in j.step itself, then ensure j.step + 1 ran
    const bool ran_join = j.step >= 1 && r.seen.steps >= j.step;
    const std::string join_step_order = ran_join ? r.seen.per_step[static_cast<std::size_t>(j.step - 1)] : std::string("no step");
    check(ran_join && join_step_order.empty(), "the system after it in that step reads neither event: " + join_step_order);
    for (int f = 0; f < 240 && r.seen.steps <= j.step; ++f) r.client->update(r.now += kFrame);
    const bool ran_next = j.step >= 1 && r.seen.steps >= j.step + 1;
    const std::string next_step_order = ran_next ? r.seen.per_step[static_cast<std::size_t>(j.step)] : std::string("no step");
    check(ran_next && next_step_order == "DC" && r.seen.order == "DC" && r.seen.close_step == j.step + 1 && r.seen.code == 0x2c1,
          "the next step lists Disconnected with the server's code, then Connecting: " + next_step_order + " / " + r.seen.order + " " + std::to_string(r.seen.code));
    check(step_until_in_game(*r.server, r.now, {r.client.get()}), "the new connection is in game");
    check(r.seen.order == "DC", "each once: " + r.seen.order);
}

// A span of the step's received events a system took before its own Join stays valid: the Join reads the close's events into other lists.
JAGE_TEST(hosting, a_join_in_a_step_keeps_the_received_list_a_system_holds) {
    ClosedUnread r(481, false);
    if (!r.ready) return;
    InStepJoin j;
    j.server = r.server.get();
    j.client = r.client.get();
    j.seen = &r.seen;
    j.now = &r.now;
    j.token = token_for(r.at, 482);
    j.burst = 200;
    jage::sim::System s;
    s.name = "hosting.join_after_burst";
    s.order = -1;
    s.main = &join_after_close;
    s.user = &j;
    (void)r.client->simulation().add(std::move(s));
    ecs::Query connections(r.server->world(), ecs::QueryDesc{{ecs::type_id<NetConnection>()}, {}, {}, {}, false});
    ecs::Entity conn{};
    connections.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) conn = v.entities()[0]; });
    // one event for the step the Join runs in, so the system holds a list with an element
    check(r.server->server()->send(HoldNotice{999}, conn, true), "the server sends one event first");
    r.server->update(r.now += kFrame);
    jage::platform::sleep_ns(2'000'000);
    j.go = true;
    for (int f = 0; f < 240 && !j.done; ++f) r.client->update(r.now += kFrame);
    check(j.closed && j.joined, "a step system sees the close finish and joins again: " + j.error);
    check(j.held_kept && j.held_size >= 1, "the list it held before the Join is the step's list after it, " + std::to_string(j.held_size) + " events");
    for (int f = 0; f < 60; ++f) r.client->update(r.now += kFrame);
    check(r.seen.notices >= 101 && r.seen.notices <= 201 && r.seen.notice_earlier, "the steps after it read 101 to 201 notices, the last marked as the earlier connection's: " + std::to_string(r.seen.notices));
}

namespace {
// A step system that counts the Connecting events it reads, and one that switches the client to `token` once `go` is set.
struct Counter {
    Session* client = nullptr;
    int connecting = 0, steps = 0;
};
struct Switcher {
    Session* client = nullptr;
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    bool go = false, done = false, switched = false;
    std::string error;
};
void count_connecting(ecs::World&, const jage::sim::Tick&, void* user) {
    Counter& c = *static_cast<Counter*>(user);
    ++c.steps;
    for (const NetConnectionEvent& e : c.client->client()->connection_events()) c.connecting += e.state == NetLinkState::Connecting ? 1 : 0;
}
}  // namespace

// A switch called by a step system (as persist.zone.follow does): a system before and one after the caller each read Connecting once.
JAGE_TEST(hosting, an_in_step_switch_lists_connecting_once_to_a_system_before_and_one_after_its_caller) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "in-step-handover";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    Counter before, after;
    before.client = after.client = &client;
    Switcher caller;
    caller.client = &client;
    caller.token = token_for(at, 452);
    const auto add = [&](std::string_view name, std::int32_t order, void (*fn)(ecs::World&, const jage::sim::Tick&, void*), void* user) {
        jage::sim::System s;
        s.name = name;
        s.order = order;
        s.main = fn;
        s.user = user;
        (void)client.simulation().add(std::move(s));
    };
    add("hosting.before_handover", -1, count_connecting, &before);
    add("hosting.handover", 0, [](ecs::World&, const jage::sim::Tick&, void* user) {
        Switcher& s = *static_cast<Switcher*>(user);
        if (!s.go || s.done) return;
        s.done = true;
        s.switched = s.client->switch_server(s.token, s.error);
    }, &caller);
    add("hosting.after_handover", 1, count_connecting, &after);
    std::string error;
    check(client.connect_udp(token_for(at, 451), error), "the client connects: " + error);
    check(step_until_in_game(server, now, {&client}), "it is in game");
    before.connecting = after.connecting = 0;
    caller.go = true;
    check(step_until(server, client, now, [&] { return caller.done && before.steps >= 1 && after.steps >= 1; }) && caller.switched, "a step system switches: " + caller.error);
    const int at_switch = after.steps;
    check(step_until(server, client, now, [&] { return after.steps >= at_switch + 10; }), "ten more steps run");
    check(before.connecting == 1 && after.connecting == 1,
          "the system before the caller and the one after it read Connecting once each: " + std::to_string(before.connecting) + " " + std::to_string(after.connecting));
}

// A net_connect refused after the close was seen (a loopback endpoint without a server) leaves that close unread and lists nothing.
JAGE_TEST(hosting, a_refused_net_connect_leaves_an_unread_close_unread) {
    std::int64_t now = 1'000'000'000;
    net::LoopbackHub hub;
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    const std::uint64_t id = register_session(std::make_unique<Session>(co));
    struct Drop {
        std::uint64_t id = 0;
        ~Drop() { (void)destroy_session(id); }
    } drop;
    drop.id = id;
    Session& client = *find_session(id);
    const net::Address nobody = net::Address::local(91);
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    net::TokenRequest req;
    req.client_id = 601;
    req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
    req.expire_seconds = 60;
    req.timeout_seconds = 1;
    req.servers = std::span<const net::Address>(&nobody, 1);
    req.key_id = kLocalKeyId;
    check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
    check(client.connect(token, std::make_unique<net::LoopbackLink>(hub, 92)), "the client connects to an address nobody serves");
    for (int f = 0; f < 240 && client.transport_client()->state() != net::ClientState::Disconnected; ++f) client.update_transport(now += kFrame);
    const ecs::Entity conn = client.client()->connection();
    check(client.transport_client()->state() == net::ClientState::Disconnected && client.world().get_read<NetConnection>(conn)->state == NetLinkState::Connecting,
          "the transport gave up and no receive read it");
    constexpr std::string_view endpoint = "loopback";
    check(jage::scripting::api().net_connect != nullptr, "the net functions are in the scripting table");
    if (jage::scripting::api().net_connect == nullptr) return;
    const std::int32_t joined = jage::scripting::api().net_connect(jage::scripting::handle(client.world()), endpoint.data(), static_cast<std::uint32_t>(endpoint.size()));
    check(joined == 0, "a loopback connect without a loopback server is refused");
    check(client.world().get_read<NetConnection>(conn)->state == NetLinkState::Connecting, "the close stays unread");
    std::vector<NetConnectionEvent> listed;
    for (int f = 0; f < 240 && listed.empty(); ++f) {
        client.update(now += kFrame);
        listed.assign(client.client()->connection_events().begin(), client.client()->connection_events().end());
    }
    check(listed.size() == 1 && listed[0].state == NetLinkState::Disconnected && listed[0].reason == NetDisconnectReason::ConnectFailed,
          "the next update reads it as before, ConnectFailed once: " + std::to_string(listed.size()) + " events");
}

// A switch on a world that lost its connection is a rejoin: the request it left closes nothing, and it is in no game before the welcome.
JAGE_TEST(hosting, a_switch_after_a_loss_rejoins_and_is_not_in_game_before_the_welcome) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "switch-lost";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    std::string error;
    check(client.connect_udp(token_for(at, 411), error), "the client connects");
    check(step_until_in_game(server, now, {&client}), "it is in game");
    ecs::World& cw = client.world();
    const ecs::Entity conn = client.client()->connection();
    cw.add(conn, ecs::type_id<NetDisconnectRequest>());
    check(step_until(server, client, now, [&] { return cw.get_read<NetConnection>(conn)->state == NetLinkState::Disconnected; }), "it closes itself");
    check(client.switch_server(token_for(at, 412), error), "the switch connects: " + error);
    bool early = false;
    const auto arrived = [&] {
        if (cw.get_read<NetConnection>(conn)->state != NetLinkState::Connected) early = early || cw.has<NetInGame>(conn) || cw.has<NetConnectionId>(conn);
        return count<NetOwnedLocally>(cw) != 0 || cw.get_read<NetConnection>(conn)->state == NetLinkState::Disconnected;
    };
    check(step_until(server, client, now, arrived), "its body arrives or the connection closes");
    check(!early, "before the welcome the connection has no id and is in no game");
    check(cw.get_read<NetConnection>(conn)->state == NetLinkState::Connected && cw.has<NetInGame>(conn) && !cw.has<NetDisconnectRequest>(conn), "the new connection is in game, and the old request is gone");
}

// A ticketed client behind the network simulator joins a hosted server over UDP and crosses to another: the profile goes along and each connection counts its own losses.
JAGE_TEST(hosting, a_ticketed_client_stays_behind_its_simulator_over_a_switch) {
    std::int64_t now = 0;
    const auto options = [&](NetRole role, const char* name) {
        SessionOptions o;
        o.role = role;
        o.name = name;
        o.clock = [&now] { return now; };
        return o;
    };
    Session west(options(NetRole::Server, "simulated-west")), east(options(NetRole::Server, "simulated-east")), client(options(NetRole::Client, "simulated-client"));
    net::Address at_west, at_east;
    udp_server(west, at_west);
    udp_server(east, at_east);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    net::SimPath line;
    line.outgoing.latency_ms = line.incoming.latency_ms = 80;
    line.outgoing.loss = line.incoming.loss = 0.03;
    line.seed = 3669;
    std::string error;
    const auto behind_line = [&](const std::string& where, std::uint64_t switches) {
        const bool lost = jage::test::step_real_until(now, [&](std::int64_t at) { west.update(at); east.update(at); client.update(at); }, [&] {
            const net::SimulatedLink* l = client.simulated_link();
            return l != nullptr && client.client()->stats().switches == switches && in_game(client) && count<NetOwnedLocally>(client.world()) != 0 && l->outgoing_stats().lost != 0 &&
                   l->incoming_stats().lost != 0;
        });
        check(lost, where + ": its body arrives and datagrams are lost both ways");
        if (!lost) return;
        const net::SimulatedLink& l = *client.simulated_link();
        const double rtt = client.transport_client()->connection_stats().rtt_ms;
        std::printf("  %s: rtt %.1f ms, lost %llu of %llu out, %llu of %llu in\n", where.c_str(), rtt, static_cast<unsigned long long>(l.outgoing_stats().lost),
                    static_cast<unsigned long long>(l.outgoing_stats().sent), static_cast<unsigned long long>(l.incoming_stats().lost), static_cast<unsigned long long>(l.incoming_stats().sent));
        check(rtt >= 155.0, where + ": the round trip holds 80 ms each way");
    };
    check(client.connect_udp(token_for(at_west, 421), error, &line), "the client connects: " + error);
    behind_line("the first server", 0);
    check(client.switch_server(token_for(at_east, 422), error), "the switch connects: " + error);
    behind_line("the second server", 1);

    net::SimProfile calm;
    calm.latency_ms = 20;
    check(client.set_simulated_profile(calm, calm), "the profiles change on a ticketed connection");
    check(client.switch_server(token_for(at_west, 423), error) && client.simulated_link()->path().incoming.latency_ms == 20, "the switch keeps the changed profiles: " + error);
    line.outgoing.latency_ms = 5;
    check(client.switch_server(token_for(at_east, 424), error, {}, &line) && client.simulated_link()->path().outgoing.latency_ms == 5, "a switch that names a line gets it: " + error);
}

// An event component the game makes while its connection reads Disconnected is refused like a sent event: the rejoin drops it.
JAGE_TEST(hosting, an_event_entity_made_while_disconnected_never_reaches_the_next_server) {
    register_event_component(ecs::type_id<HoldFlag>(), kRouteToServer);
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "lost-events";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    std::string error;
    check(client.connect_udp(token_for(at, 421), error), "the client connects");
    check(step_until_in_game(server, now, {&client}), "it is in game");
    ecs::World& cw = client.world();
    const ecs::Entity conn = client.client()->connection();
    cw.add(conn, ecs::type_id<NetDisconnectRequest>());
    check(step_until(server, client, now, [&] { return cw.get_read<NetConnection>(conn)->state == NetLinkState::Disconnected; }), "it closes itself");
    const ecs::Entity flag = cw.create<HoldFlag, NetEventTarget>();
    cw.get<HoldFlag>(flag)->n = 9;
    check(!client.client()->send(HoldCall{9}), "a typed event is refused while disconnected");
    client.update(now += kStep30);
    check(client.connect_udp(token_for(at, 422), error), "it connects again: " + error);
    ecs::Query flags(server.world(), ecs::QueryDesc{{ecs::type_id<HoldFlag>(), ecs::type_id<NetEventSource>()}, {}, {}, {}, false});
    std::size_t seen = 0;
    const auto settled = [&] {
        seen += flags.entity_count();
        return count<NetOwnedLocally>(cw) != 0 || cw.get_read<NetConnection>(conn)->state == NetLinkState::Disconnected;
    };
    check(step_until(server, client, now, settled), "its body arrives or the connection closes");
    for (int i = 0; i < 10; ++i) {
        server.update(now += kStep30);
        client.update(now);
        seen += flags.entity_count();
    }
    check(cw.get_read<NetConnection>(conn)->state == NetLinkState::Connected, "the new connection is connected");
    check(seen == 0 && !cw.alive(flag), "the event entity made while disconnected is gone and the server never got it: " + std::to_string(seen));
}

// Ticket flag bits 8 to 15 belong to the game: the engine reads bit 0 (a game master) and hands the rest to the admission unchanged.
JAGE_TEST(hosting, the_games_ticket_flag_bits_reach_its_admission_unchanged) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "harbour";
    so.clock = [&] { return now; };
    Session server(so);
    check(host(server, "harbour"), "a server session is hosted");
    std::string error;
    check(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
    (void)player_prefab(server);
    GameAdmission admission;
    add_game_admission(server, admission);
    const net::Address at = server.listen_address();
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&] { return now; };
    Session client(co);
    (void)player_prefab(client);
    check(join(client), "a client session joins");
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    net::TokenRequest req;
    req.client_id = 300;
    req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
    req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;
    req.servers = std::span<const net::Address>(&at, 1);
    req.key_id = kLocalKeyId;
    constexpr std::uint32_t kGameBits = 0xff00u;
    write_ticket(NetTicket{7, 42, kGameBits | kTicketGameMaster}, req.user_data);
    check(net::issue_connect_token(local_token_key(), req, token), "a token with the game's bits is issued");
    check(client.connect_udp(token, error), "the client connects");
    (void)jage::test::step_paced_until(now, 1'000'000'000 / 60, [&](std::int64_t at) { server.update(at); client.update(at); }, [&] { return !admission.flags.empty(); });
    check(admission.flags.size() == 1 && admission.flags[0] == (kGameBits | kTicketGameMaster), "the admission reads bits 8 to 15 and bit 0 as the token carried them");
}

// A client world's Setup system calls join and connects during its own step: deferred to the step's safe point so the world keeps stepping and reaches in-game.
JAGE_TEST(hosting, a_join_from_a_system_of_the_joining_world_keeps_stepping_and_reaches_in_game) {
    std::int64_t now = 0;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "join-in-step";
    so.clock = [&] { return now; };
    Session server(so);
    net::Address at;
    udp_server(server, at);

    struct SetupState {
        Session* client = nullptr;
        net::Address at{};
        std::uint64_t client_id = 0;
        bool joined = false;
        bool connected = false;
        int runs = 0;
    };
    const jage::sim::Group groups[2] = {jage::sim::Group::Simulation, jage::sim::Group::Input};
    std::unique_ptr<Session> clients[2];
    SetupState states[2];
    for (int i = 0; i < 2; ++i) {
        SessionOptions co;
        co.role = NetRole::Client;
        co.name = i == 0 ? "setup-sim" : "setup-input";
        co.clock = [&] { return now; };
        clients[i] = std::make_unique<Session>(co);
        (void)player_prefab(*clients[i]);
        states[i] = SetupState{clients[i].get(), at, 600u + static_cast<std::uint64_t>(i), false, false, 0};
        jage::sim::System setup;
        setup.name = i == 0 ? "hosting.test.setup_sim" : "hosting.test.setup_input";
        setup.group = groups[i];
        setup.main = [](ecs::World&, const jage::sim::Tick&, void* user) {
            auto& st = *static_cast<SetupState*>(user);
            ++st.runs;
            if (st.runs == 1) {
                st.joined = join(*st.client);
                std::string error;
                st.connected = st.joined && st.client->connect_udp(token_for(st.at, st.client_id), error);
            }
        };
        setup.user = &states[i];
        (void)clients[i]->simulation().add(std::move(setup));
    }

    // Step on the real clock until both clients reach in-game or the setup system clearly stalled
    int iter = 0;
    bool stalled = false;
    (void)jage::test::step_paced_until(now, 1'000'000'000 / 60, [&](std::int64_t at) {
        server.update(at);
        clients[0]->update(at);
        clients[1]->update(at);
        stalled = ++iter == 60 && (states[0].runs <= 1 || states[1].runs <= 1);
    }, [&] { return stalled || (in_game(*clients[0]) && in_game(*clients[1]) && count<NetOwnedLocally>(clients[0]->world()) == 1 && count<NetOwnedLocally>(clients[1]->world()) == 1); });
    check(!stalled, "neither client stopped stepping after join() in its own system (runs: " + std::to_string(states[0].runs) + ", " + std::to_string(states[1].runs) + ")");
    for (int i = 0; i < 2; ++i) {
        check(states[i].joined && states[i].connected, "client " + std::to_string(i) + " joined and connected from its setup system");
        check(states[i].runs >= 2, "client " + std::to_string(i) + " setup system kept running (" + std::to_string(states[i].runs) + ")");
        check(in_game(*clients[i]), "client " + std::to_string(i) + " reached in-game");
        ecs::World& cw = clients[i]->world();
        const ecs::Entity conn = clients[i]->client()->connection();
        const ecs::Entity target = ecs::Entity::from_id(cw.get_read<NetCommandTarget>(conn)->target.id);
        check(cw.alive(target) && cw.has<NetActor>(target) && cw.has<NetOwnedLocally>(target), "client " + std::to_string(i) + " steers its own player actor");
    }
}

// A join from a parallel chunk system cannot be deferred safely and is refused with an Error naming the rule; the world keeps stepping.
JAGE_TEST(hosting, a_join_from_a_parallel_chunk_system_is_refused_with_an_error) {
    std::int64_t now = 0;
    SessionOptions co;
    co.role = NetRole::Client;
    co.name = "chunk-join";
    co.clock = [&] { return now; };
    Session client(co);
    (void)client.world().create<HoldFlag>();
    ecs::Query q(client.world(), ecs::QueryDesc{{ecs::type_id<HoldFlag>()}, {}, {}, {}, false});
    struct ChunkState {
        Session* client = nullptr;
        bool returned = true;
        int runs = 0;
    } state{&client, true, 0};
    jage::sim::System sys;
    sys.name = "hosting.test.chunk_join";
    sys.group = jage::sim::Group::Simulation;
    sys.query = &q;
    sys.reads = {ecs::type_id<HoldFlag>()};
    sys.each = [](ecs::World&, ecs::ChunkView&, const jage::sim::Tick&, void* user) {
        auto& st = *static_cast<ChunkState*>(user);
        ++st.runs;
        if (st.runs == 1) st.returned = join(*st.client);
    };
    sys.user = &state;
    (void)client.simulation().add(std::move(sys));
    bool saw_error = false;
    {
        jage::core::ThreadErrorScope scope;
        client.simulation().step_once();
        saw_error = scope.errors() >= 1 && scope.first_error().find("chunk") != std::string_view::npos;
    }
    client.simulation().step_once();
    check(!state.returned && saw_error, "join from a parallel chunk system is refused with an error naming the rule");
    check(state.runs == 2, "the world keeps stepping after the refusal");
}

// An in-process client connected through SimulatedLink runs its transport RTT, loss detection and PTO probes strictly on the stepped clock,
// independent of wall-clock stalls, while external UDP peers still switch a server to the real clock.
JAGE_TEST(hosting, a_simulated_link_runs_transport_rtt_loss_and_probes_on_the_stepped_clock) {
    const NetClockGuard guard;
    const JageApi& api = jage::scripting::api();
    JageSim* s_sim = api.net_world_create(1, "sim.server", 10, 30);
    JageSim* c_sim = api.net_world_create(2, "sim.client", 10, 30);
    check(s_sim != nullptr && c_sim != nullptr, "server and client worlds created");
    JageWorld* sw = api.sim_world(s_sim);
    JageWorld* cw = api.sim_world(c_sim);
    const std::string_view ep = "loopback:clocktest";
    check(api.net_listen(sw, ep.data(), static_cast<std::uint32_t>(ep.size())) == 1, "server listens on named loopback");

    // Validation: invalid profile and remote UDP endpoint are refused.
    double bad_loss[10] = {75.0, 0.0, 1.5, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    check(api.net_connect_simulated(cw, ep.data(), static_cast<std::uint32_t>(ep.size()), bad_loss, nullptr, 7) == 0, "loss > 1 refused");
    double bad_neg[10] = {-1.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    check(api.net_connect_simulated(cw, ep.data(), static_cast<std::uint32_t>(ep.size()), bad_neg, nullptr, 7) == 0, "negative latency refused");
    double good[10] = {75.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    const std::string_view remote = "udp://127.0.0.1:1";
    check(api.net_connect_simulated(cw, remote.data(), static_cast<std::uint32_t>(remote.size()), good, nullptr, 7) == 0, "non-in-process endpoint refused");

    check(api.net_connect_simulated(cw, ep.data(), static_cast<std::uint32_t>(ep.size()), good, nullptr, 7) == 1, "simulated connect succeeds");
    Session* server = session_of(jage::scripting::world_of(sw));
    Session* client = session_of(jage::scripting::world_of(cw));
    check(server != nullptr && client != nullptr && client->simulated_link() != nullptr, "session holds SimulatedLink");
    check(!server->beyond_process() && !client->beyond_process(), "both sessions stay on the stepped clock");

    // Deliberate 60 ms wall-clock stall before stepping must not perturb the simulated RTT.
    jage::platform::sleep_ns(60'000'000);
    std::int64_t step_t = 0;
    constexpr std::int64_t kTick = 1'000'000'000 / 30;
    const std::int64_t wall0 = jage::platform::monotonic_ns();
    for (int i = 0; i < 90; ++i) {
        api.net_update(step_t += kTick);
        if (client->client()->connection().valid() && !client->world().has<NetInGame>(client->client()->connection()))
            (void)client->world().add(client->client()->connection(), ecs::type_id<NetInGame>());
    }
    const double wall_ms = static_cast<double>(jage::platform::monotonic_ns() - wall0) / 1e6;
    check(client->transport_client()->state() == net::ClientState::Connected, "client connected over SimulatedLink");
    check(!server->beyond_process() && !client->beyond_process(), "still on stepped clock after connect");
    const net::ConnectionStats st0 = client->transport_client()->connection_stats();
    const double rtt_before_stall = st0.rtt_ms;
    check(rtt_before_stall >= 140.0 && rtt_before_stall <= 205.0, "stepped RTT matches 75 ms one-way: " + std::to_string(rtt_before_stall));
    jage::test::hang_guard("replication.hosting simulated link 3 s connect run", wall_ms, 2000.0, "ms");

    // A real wall-clock sleep between stepped updates does not inflate RTT.
    jage::platform::sleep_ns(80'000'000);
    for (int i = 0; i < 6; ++i) api.net_update(step_t += kTick);
    const net::ConnectionStats st1 = client->transport_client()->connection_stats();
    const double rtt_after_stall = st1.rtt_ms;
    check(std::fabs(rtt_after_stall - rtt_before_stall) < 0.5, "80 ms wall stall did not jump stepped RTT: " + std::to_string(rtt_after_stall));

    // Pause simulation input traffic during a 100% blackout so PTO probes fire strictly on the stepped clock in virtual time.
    check(api.sim_set_time_scale(c_sim, 0.0) == 1, "client simulation paused for PTO probe check");
    double blackout[10] = {75.0, 0.0, 1.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    check(api.net_simulated_link_profile(cw, blackout, blackout) == 1, "profile updated to blackout");
    for (int i = 0; i < 4; ++i) api.net_update(step_t += kTick);  // drain packets already in flight from before blackout
    const std::uint64_t pto_before = client->transport_client()->connection_stats().pto_count;
    const std::uint8_t msg[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    check(client->transport_client()->send(kChannelReliable, msg) == net::SendResult::Queued, "queued reliable probe payload");
    const std::int64_t blackout_wall0 = jage::platform::monotonic_ns();
    api.net_update(step_t += kTick);
    // Advance past three backed-off PTO intervals (1x, 2x, 4x) on the stepped clock in sub-millisecond wall time.
    api.net_update(step_t += 500'000'000);
    api.net_update(step_t += 1'100'000'000);
    api.net_update(step_t += 2'200'000'000);
    const double blackout_wall_ms = static_cast<double>(jage::platform::monotonic_ns() - blackout_wall0) / 1e6;
    const net::ConnectionStats st_blackout = client->transport_client()->connection_stats();
    std::uint64_t out_stats[7]{}, in_stats[7]{};
    check(api.net_simulated_link_stats(cw, out_stats, in_stats) == 1, "read simulated link stats");
    check(out_stats[2] > 0 && in_stats[2] > 0, "SimulatedLink dropped outgoing and incoming datagrams");
    check(st_blackout.pto_count >= pto_before + 3, "3 PTO probes fired on the stepped clock: " + std::to_string(st_blackout.pto_count - pto_before));
    jage::test::hang_guard("replication.hosting simulated link 3.8 s blackout PTO run", blackout_wall_ms, 1000.0, "ms");

    // Restore link to 75 ms / 0% loss and unpause: loss detection marks dropped packets and recovers cleanly.
    check(api.net_simulated_link_profile(cw, good, good) == 1, "profile restored");
    check(api.sim_set_time_scale(c_sim, 1.0) == 1, "client simulation resumed");
    for (int i = 0; i < 45; ++i) api.net_update(step_t += kTick);
    const net::ConnectionStats st_after = client->transport_client()->connection_stats();
    check(st_after.packets_lost > st1.packets_lost, "loss detection ran on the stepped clock after recovery");
    check(client->transport_client()->state() == net::ClientState::Connected, "session stayed connected through blackout recovery");
    std::printf("  simulated link clock: rtt %.1f ms (after 80 ms stall %.1f ms), pto +%llu in %.1f ms wall, lost +%llu\n",
                st0.rtt_ms, st1.rtt_ms, static_cast<unsigned long long>(st_blackout.pto_count - pto_before),
                blackout_wall_ms, static_cast<unsigned long long>(st_after.packets_lost - st1.packets_lost));

    // Real transport behaviour unchanged: an in-process simulated client to a UDP server stays stepped,
    // while an external UDP peer still switches that UDP server onto the real clock.
    JageSim* udp_s_sim = api.net_world_create(1, "sim.udp.server", 10, 30);
    JageSim* udp_c_sim = api.net_world_create(2, "sim.udp.client", 10, 30);
    check(udp_s_sim != nullptr && udp_c_sim != nullptr, "UDP server and client worlds created");
    JageWorld* usw = api.sim_world(udp_s_sim);
    JageWorld* ucw = api.sim_world(udp_c_sim);
    const std::string_view udp_ep = "udp://127.0.0.1:0";
    const std::uint32_t port = api.net_listen(usw, udp_ep.data(), static_cast<std::uint32_t>(udp_ep.size()));
    check(port != 0, "UDP server listens on ephemeral port");
    const std::string local_udp = "udp://127.0.0.1:" + std::to_string(port);
    check(api.net_connect_simulated(ucw, local_udp.data(), static_cast<std::uint32_t>(local_udp.size()), good, nullptr, 11) == 1,
          "in-process simulated client connects to local UDP server");
    Session* udp_server = session_of(jage::scripting::world_of(usw));
    Session* udp_client = session_of(jage::scripting::world_of(ucw));
    for (int i = 0; i < 45; ++i) api.net_update(step_t += kTick);
    check(udp_client->transport_client()->state() == net::ClientState::Connected, "UDP in-process simulated client connected");
    check(!udp_server->beyond_process() && !udp_client->beyond_process(), "in-process simulated link over UDP port stays stepped");

    const net::Address at = net::Address::ipv4(127, 0, 0, 1, static_cast<std::uint16_t>(port));
    SessionOptions oo;
    oo.role = NetRole::Client;
    Session external(oo);
    std::string error;
    check(external.connect_udp(token_for(at, 900), error), "external UDP client connects");
    bool went_real = false;
    for (const jage::test::HangDeadline wait; !went_real && wait.open();) {
        api.net_update(step_t += kTick);
        external.update();
        went_real = udp_server->beyond_process();
        if (!went_real) jage::platform::sleep_ns(1'000'000);
    }
    check(went_real, "real external UDP peer still switches the server to the real clock");
    external.disconnect();
    for (const jage::test::HangDeadline wait; udp_server->beyond_process() && wait.open();) {
        api.net_update(step_t += kTick);
        external.update();
        jage::platform::sleep_ns(1'000'000);
    }

    api.net_world_destroy(udp_c_sim);
    api.net_world_destroy(udp_s_sim);
    api.net_world_destroy(c_sim);
    api.net_world_destroy(s_sim);
}

// Unknown loopback names and duplicate loopback names are refused; out-of-range SimProfile values are refused.
JAGE_TEST(hosting, a_simulated_link_refuses_unknown_or_duplicate_loopback_names_and_out_of_range_profiles) {
    const NetClockGuard guard;
    const JageApi& api = jage::scripting::api();
    JageSim* sa = api.net_world_create(1, "sim.alpha", 9, 30);
    JageSim* sb = api.net_world_create(1, "sim.beta", 8, 30);
    JageSim* c = api.net_world_create(2, "sim.c", 5, 30);
    JageWorld* swa = api.sim_world(sa);
    JageWorld* swb = api.sim_world(sb);
    JageWorld* cw = api.sim_world(c);

    const std::string_view alpha = "loopback:alpha";
    const std::string_view beta = "loopback:beta";
    const std::string_view typo = "loopback:typo";
    const std::string_view bare = "loopback";
    check(api.net_listen(swa, alpha.data(), static_cast<std::uint32_t>(alpha.size())) == 1, "server A claims loopback:alpha");

    // a second live server taking a loopback name already in use is refused.
    {
        jage::core::ThreadErrorScope scope;
        const std::uint32_t dup = api.net_listen(swb, alpha.data(), static_cast<std::uint32_t>(alpha.size()));
        check(dup == 0 && scope.errors() >= 1, "duplicate loopback name refused");
    }
    check(api.net_listen(swb, beta.data(), static_cast<std::uint32_t>(beta.size())) == 1, "server B claims loopback:beta");

    // an unknown loopback name is refused for both simulated and plain connects (never falls back to last server).
    double good[10] = {20.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    {
        jage::core::ThreadErrorScope scope;
        const std::int32_t ok_sim = api.net_connect_simulated(cw, typo.data(), static_cast<std::uint32_t>(typo.size()), good, nullptr, 1);
        check(ok_sim == 0 && scope.errors() >= 1 && scope.first_error().find("typo") != std::string_view::npos,
              "simulated connect refuses unknown loopback name naming it");
    }
    {
        jage::core::ThreadErrorScope scope;
        const std::int32_t ok_plain = api.net_connect(cw, typo.data(), static_cast<std::uint32_t>(typo.size()));
        check(ok_plain == 0 && scope.errors() >= 1 && scope.first_error().find("typo") != std::string_view::npos,
              "plain connect refuses unknown loopback name naming it");
    }

    // S3: out-of-range profile values (latency, jitter, reorder_ms > 60000 ms; 0 < bandwidth < 1 kbps; burst_length > 1e6) are refused.
    const double huge_lat[10] = {1e20, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    const double over_lat[10] = {60001.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    const double over_jit[10] = {10.0, 60001.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    const double over_reo[10] = {10.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.1, 60001.0, 0.0, 65536.0};
    const double tiny_bw[10] = {10.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 1e-300, 65536.0};
    const double sub_bw[10] = {10.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.5, 65536.0};
    const double huge_burst[10] = {10.0, 0.0, 0.0, 0.1, 1e7, 0.0, 0.0, 0.0, 0.0, 65536.0};
    for (const double* bad : {huge_lat, over_lat, over_jit, over_reo, tiny_bw, sub_bw, huge_burst}) {
        jage::core::ThreadErrorScope scope;
        const std::int32_t r = api.net_connect_simulated(cw, alpha.data(), static_cast<std::uint32_t>(alpha.size()), bad, nullptr, 2);
        check(r == 0 && scope.errors() >= 1 && scope.first_error().find("profile") != std::string_view::npos,
              "out-of-range SimProfile value refused: " + std::string(scope.first_error()));
    }

    // Bare "loopback" still connects to the last listening server (server B).
    check(api.net_connect_simulated(cw, bare.data(), static_cast<std::uint32_t>(bare.size()), good, nullptr, 3) == 1,
          "bare loopback connects to last listening server");
    std::int64_t t = 0;
    constexpr std::int64_t kTick = 1'000'000'000 / 30;
    for (int i = 0; i < 30; ++i) api.net_update(t += kTick);
    Session* s_alpha = session_of(jage::scripting::world_of(swa));
    Session* s_beta = session_of(jage::scripting::world_of(swb));
    check(s_beta->transport_server()->client_count() == 1 && s_alpha->transport_server()->client_count() == 0,
          "bare loopback connected to server B, not A");

    api.net_world_destroy(c);
    api.net_world_destroy(sb);
    api.net_world_destroy(sa);
}

// Lifetime orders (two simulated clients, same-frame disconnect+reconnect flushing close packets,
// destroy while close is held, and server destroyed first while a simulated client is still connected).
JAGE_TEST(hosting, a_simulated_link_flushes_close_on_reconnect_and_handles_lifetime_orders) {
    const NetClockGuard guard;
    const JageApi& api = jage::scripting::api();
    JageSim* s_sim = api.net_world_create(1, "life.server", 11, 30);
    JageSim* c1_sim = api.net_world_create(2, "life.c1", 7, 30);
    JageSim* c2_sim = api.net_world_create(2, "life.c2", 7, 30);
    JageWorld* sw = api.sim_world(s_sim);
    JageWorld* c1w = api.sim_world(c1_sim);
    JageWorld* c2w = api.sim_world(c2_sim);
    const std::string_view ep = "loopback:life";
    check(api.net_listen(sw, ep.data(), static_cast<std::uint32_t>(ep.size())) == 1, "life server listens");

    double slow[10] = {75.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    check(api.net_connect_simulated(c1w, ep.data(), static_cast<std::uint32_t>(ep.size()), slow, nullptr, 42) == 1, "client 1 connects");
    check(api.net_connect_simulated(c2w, ep.data(), static_cast<std::uint32_t>(ep.size()), slow, nullptr, 42) == 1, "client 2 connects");

    Session* server = session_of(jage::scripting::world_of(sw));
    Session* c1 = session_of(jage::scripting::world_of(c1w));
    Session* c2 = session_of(jage::scripting::world_of(c2w));
    std::int64_t t = 0;
    constexpr std::int64_t kTick = 1'000'000'000 / 30;
    for (int i = 0; i < 60; ++i) api.net_update(t += kTick);
    check(c1->transport_client()->state() == net::ClientState::Connected && c2->transport_client()->state() == net::ClientState::Connected,
          "both simulated clients connected");
    check(server->transport_server()->client_count() == 2, "server has two connected clients");

    // Distinct client_ids for two clients sharing the same seed on one server.
    std::vector<std::uint64_t> ids;
    ecs::Query conn_q(server->world(), ecs::QueryDesc{{ecs::type_id<NetConnection>()}, {}, {}, {}, false});
    conn_q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            ids.push_back(server->world().get_read<NetConnection>(v.entities()[i])->client_id);
    });
    check(ids.size() == 2 && ids[0] != ids[1], "two simulated clients on one server receive distinct client ids");

    // disconnect c1 until transport is Disconnected, then reconnect in the SAME frame (close packets are held in SimulatedLink).
    api.net_disconnect(c1w);
    for (int i = 0; i < 30 && c1->transport_client()->state() != net::ClientState::Disconnected; ++i)
        api.net_update(t += kTick);
    check(c1->transport_client()->state() == net::ClientState::Disconnected, "c1 reached Disconnected");
    // Reconnect immediately in the same frame before the 75 ms close datagrams would otherwise expire.
    check(api.net_connect_simulated(c1w, ep.data(), static_cast<std::uint32_t>(ep.size()), slow, nullptr, 43) == 1, "c1 reconnects in same frame");
    // Within 2 ticks (before the 75 ms new handshake arrives), the flushed close already drops the server from 2 to 1.
    for (int i = 0; i < 2; ++i) api.net_update(t += kTick);
    check(server->transport_server()->client_count() == 1,
          "flushed close packets dropped old c1 connection on server immediately: " + std::to_string(server->transport_server()->client_count()));
    for (int i = 0; i < 30; ++i) api.net_update(t += kTick);
    check(c1->transport_client()->state() == net::ClientState::Connected, "c1 reconnected cleanly");
    check(server->transport_server()->client_count() == 2,
          "server received flushed close packets and holds 2 connections (not stale 3): " + std::to_string(server->transport_server()->client_count()));

    // disconnect c2 and destroy it immediately; server must drop to 1 connection within a few steps.
    api.net_disconnect(c2w);
    api.net_world_destroy(c2_sim);
    for (int i = 0; i < 10; ++i) api.net_update(t += kTick);
    check(server->transport_server()->client_count() == 1,
          "destroying a simulated client flushes its close packets so server drops to 1 connection: " + std::to_string(server->transport_server()->client_count()));

    // server destroyed first while simulated client c1 is still connected.
    api.net_world_destroy(s_sim);
    for (int i = 0; i < 10; ++i) api.net_update(t += kTick);
    api.net_world_destroy(c1_sim);
}

// Once an unstepped connect anchors the network clock, subsequent plain connects and net_receive read the same anchor
// so no world clamps ahead of the first stepped NetWorlds.Update(t).
JAGE_TEST(hosting, an_unstepped_connect_anchors_plain_connects_and_receives_until_the_first_step) {
    const NetClockGuard guard;
    const JageApi& api = jage::scripting::api();
    JageSim* s_sim = api.net_world_create(1, "anc.server", 10, 30);
    JageSim* c1_sim = api.net_world_create(2, "anc.c1", 6, 30);
    JageSim* c2_sim = api.net_world_create(2, "anc.c2", 6, 30);
    JageWorld* sw = api.sim_world(s_sim);
    JageWorld* c1w = api.sim_world(c1_sim);
    JageWorld* c2w = api.sim_world(c2_sim);
    const std::string_view ep = "loopback:anchor";
    check(api.net_listen(sw, ep.data(), static_cast<std::uint32_t>(ep.size())) == 1, "anchor server listens");

    double good[10] = {20.0, 0.0, 0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 65536.0};
    check(api.net_connect_simulated(c1w, ep.data(), static_cast<std::uint32_t>(ep.size()), good, nullptr, 7) == 1, "c1 simulated connect");
    jage::platform::sleep_ns(80'000'000);
    check(api.net_connect(c2w, ep.data(), static_cast<std::uint32_t>(ep.size())) == 1, "c2 plain connect after 80 ms wall stall");
    api.net_receive(sw);
    jage::platform::sleep_ns(80'000'000);

    Session* server = session_of(jage::scripting::world_of(sw));
    Session* c1 = session_of(jage::scripting::world_of(c1w));
    Session* c2 = session_of(jage::scripting::world_of(c2w));
    constexpr std::int64_t kTick = 1'000'000'000 / 30;
    api.net_update(kTick);
    const std::int64_t s_t1 = server->now(), c1_t1 = c1->now(), c2_t1 = c2->now();
    api.net_update(2 * kTick);
    const std::int64_t s_t2 = server->now(), c1_t2 = c1->now(), c2_t2 = c2->now();
    check(s_t1 == c1_t1 && c2_t1 == c1_t1, "all three sessions start on the exact same anchor nanosecond");
    check(s_t2 - s_t1 == kTick && c1_t2 - c1_t1 == kTick && c2_t2 - c2_t1 == kTick,
          "no session clamps or stalls after the 80 ms unstepped wall sleeps");

    api.net_world_destroy(c2_sim);
    api.net_world_destroy(c1_sim);
    api.net_world_destroy(s_sim);
}

// A game that hosts and joins its own UDP server in process, run by the player's frames without NetWorlds.Update: the frame
// end moves the network clock on from the connect's anchor, so its own client is welcomed before any other process joins.
JAGE_TEST(hosting, a_frame_end_moves_the_clock_after_an_in_process_connect) {
    const NetClockGuard guard;
    const JageApi& api = jage::scripting::api();
    check(jage::scripting::host_clock() < 0, "no host clock: the network clock is unstepped");
    JageSim* s_sim = api.net_world_create(1, "own.server", 10, 30);
    JageSim* c_sim = api.net_world_create(2, "own.client", 10, 30);
    JageWorld* sw = api.sim_world(s_sim);
    JageWorld* cw = api.sim_world(c_sim);
    const std::string_view any = "udp://127.0.0.1:0";
    const std::uint32_t port = api.net_listen(sw, any.data(), static_cast<std::uint32_t>(any.size()));
    check(port != 0, "the server listens on UDP");
    const std::string own = "udp://127.0.0.1:" + std::to_string(port);
    check(api.net_connect(cw, own.data(), static_cast<std::uint32_t>(own.size())) == 1, "its own client connects in process");
    Session* server = session_of(jage::scripting::world_of(sw));
    Session* client = session_of(jage::scripting::world_of(cw));
    const std::int64_t at_connect = server->now();
    const ecs::Entity conn = client->client()->connection();
    int frames = 0;
    for (const std::int64_t end = jage::platform::monotonic_ns() + 3'000'000'000; jage::platform::monotonic_ns() < end; ++frames) {
        if (client->world().get_read<NetConnection>(conn)->state == NetLinkState::Connected) break;
        jage::platform::sleep_ns(2'000'000);
        jage::scripting::end_frame(c_sim, 1.0f / 500.0f);
    }
    const std::int64_t moved = server->now() - at_connect;
    std::printf("own client: %s after %d frames, the server's clock %lld ms past the connect\n",
                client->world().get_read<NetConnection>(conn)->state == NetLinkState::Connected ? "welcomed" : "not welcomed", frames, static_cast<long long>(moved / 1'000'000));
    check(moved > 0, "the frames moved the network clock past the connect's anchor");
    check(client->world().get_read<NetConnection>(conn)->state == NetLinkState::Connected, "the own client is welcomed within 3 s of frames");
    check(!server->beyond_process(), "no other process joined: the server stays on the network clock");
    api.net_world_destroy(c_sim);
    api.net_world_destroy(s_sim);
}

JAGE_TEST(hosting, relay_binds_the_ticket_to_the_authenticated_peer) {
    const NetClockGuard guard;
    const auto& api = jage::scripting::api();
    auto* host = api.net_world_create(1, "host", 4, 30);
    auto* member = api.net_world_create(2, "peer", 4, 30);
    auto* sw = api.sim_world(host);
    auto* cw = api.sim_world(member);
    std::array<std::uint8_t, 1200> bytes{};
    check(api.net_relay_listen(sw, 70) == 1 && api.net_relay_listen(sw, 71) == 0, "one listener per world");
    check(api.net_relay_grant(sw, 72, bytes.data(), 1024) && api.net_relay_grant(sw, 73, bytes.data(), 1024), "grant after provider authentication");
    check(!api.net_relay_connect(cw, 73, 71, bytes.data(), 1024), "another host cannot use this grant");
    check(api.net_relay_connect(cw, 73, 70, bytes.data(), 1024), "join the verified host");
    auto* client = session_of(jage::scripting::world_of(cw));
    auto* server = session_of(jage::scripting::world_of(sw))->transport_server();
    check(api.net_relay_quality(cw, 70, 38, 2500, 0x667261) == 1, "report route quality");
    const JageRelayReceiveFn none = [](void*, std::uint64_t*, std::uint8_t*, std::uint32_t) -> std::uint32_t { return 0; };
    const JageRelaySendFn away = [](void*, std::uint64_t, const std::uint8_t*, std::uint32_t) {};
    auto* relay = session_of(jage::scripting::world_of(sw))->relay();
    check(api.net_relay_exchange(sw, none, away, nullptr) == 1 && relay->any_thread(), "a provider's functions serve any thread");
    check(api.net_relay_exchange(sw, none, nullptr, nullptr) == 0 && relay->any_thread(), "half of them are refused");
    check(api.net_relay_exchange(sw, nullptr, nullptr, nullptr) == 1 && !relay->any_thread(), "two nulls end it");
    std::uint64_t peer = 0;
    for (int tick = 1; tick <= 60; ++tick) {
        api.net_update(tick * 33'333'333LL);
        while (const auto n = api.net_relay_take(cw, &peer, bytes.data(), 1200)) {
            check(peer == 70 && !api.net_relay_feed(sw, 74, bytes.data(), n), "unadmitted sender refused");
            check(api.net_relay_feed(sw, 72, bytes.data(), n) && api.net_relay_feed(sw, 73, bytes.data(), n), "other authenticated sender cannot consume the grant");
        }
        while (const auto n = api.net_relay_take(sw, &peer, bytes.data(), 1200))
            check(peer == 73 && api.net_relay_feed(cw, 70, bytes.data(), n), "reply only to the token owner");
    }
    const auto q = client->transport_client()->connection_stats().relay;
    check(q.ping_ms == 38 && q.loss_ppm == 2500 && q.pop == 0x667261, "transport exposes provider measurements");
    check(server->connected(0) && server->client_id(0) == 73 && server->stats().dropped_token > 0, "the admitted account owns the connection");
    api.net_relay_revoke(sw, 73);
    check(!api.net_relay_feed(sw, 73, bytes.data(), 1), "revoked peer cannot deliver");
    api.net_world_destroy(member);
    api.net_world_destroy(host);
}

// Whether a thread may speak over a relay changes with the provider's functions, and the keep-alive thread with it in the same call.
JAGE_TEST(hosting, the_keep_alive_thread_of_a_relay_follows_its_provider) {
    SessionOptions so, co;
    so.role = NetRole::Server;
    so.answer_while_standing = true;
    co.role = NetRole::Client;
    Session host(so), guest(co);
    const net::RelayExchange provider{[](void*, std::uint64_t*, std::uint8_t*, std::uint32_t) -> std::uint32_t { return 0; }, [](void*, std::uint64_t, const std::uint8_t*, std::uint32_t) {}, nullptr};
    std::array<std::uint8_t, net::kConnectTokenBytes> grant{};
    check(!guest.set_relay_exchange(provider), "no relay, no provider");
    check(host.listen_relay(70) && host.grant_relay(72, grant) && guest.connect_relay(72, 70, grant), "a guest connects over the relay");
    for (Session* s : {&host, &guest}) {
        check(!s->keeps_alive(), "without a provider's functions the link is the main thread's");
        check(s->set_relay_exchange(provider) && s->keeps_alive(), "with them the thread runs");
        check(s->set_relay_exchange({}) && !s->keeps_alive(), "and stops with them");
    }
}

JAGE_TEST(hosting, a_refused_relay_connect_says_why) {
    SessionOptions so, co;
    so.role = NetRole::Server;
    co.role = NetRole::Client;
    Session host(so), guest(co);
    std::array<std::uint8_t, net::kConnectTokenBytes> grant{};
    check(host.listen_relay(70) && host.grant_relay(72, grant), "a grant");
    std::vector<std::string> lines;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::vector<std::string>*>(user)->emplace_back(d.message); }, &lines);
    const bool none = guest.connect_relay(72, 70, std::array<std::uint8_t, net::kConnectTokenBytes>{});
    const bool other = guest.connect_relay(72, 71, grant);
    const bool first = guest.connect_relay(72, 70, grant), second = guest.connect_relay(72, 70, grant);
    jage::core::set_diagnostic_sink(before, before_user);
    check(!none && !other && first && !second, "one of four connects starts");
    std::string all;
    for (const std::string& l : lines) all += l + "\n";
    for (const char* why : {"over the relay was refused: not a connect token", "over the relay was refused: the grant is of another host", "over the relay was refused: its connection is still connecting"})
        check(all.find(why) != std::string::npos, std::string(why) + " in: " + all);
}

JAGE_TEST(hosting, authenticated_members_pick_direct_or_relay_independently) {
    const NetClockGuard guard;
    const auto& api = jage::scripting::api();
    auto* host = api.net_world_create(1, "host", 4, 30);
    auto* sw = api.sim_world(host);
    auto* server = session_of(jage::scripting::world_of(sw))->transport_server();
    check(api.net_relay_listen(sw, 70), "relay available");
    const auto port = api.net_relay_udp(sw, "127.0.0.1:0", 11);
    check(port != 0, "host binds an ephemeral direct port");
    const std::string endpoint = "127.0.0.1:" + std::to_string(port);
    jage::net::UdpLink silent;
    check(silent.open(jage::net::Address::ipv4(127, 0, 0, 1, 0)), "silent UDP target");
    const auto blocked = jage::net::to_string(silent.local_address());
    net::UdpLink plain;
    check(plain.open(net::Address::ipv4(127, 0, 0, 1, 0)), "ordinary UDP listener");
    server->add_link(plain);
    auto* a = api.net_world_create(2, "direct", 6, 30);
    auto* b = api.net_world_create(2, "blocked", 7, 30);
    auto* c = api.net_world_create(2, "wrong", 5, 30);
    auto* aw = api.sim_world(a);
    auto* bw = api.sim_world(b);
    auto* cw = api.sim_world(c);
    std::array<std::uint8_t, 1200> bytes{};
    check(api.net_relay_grant(sw, 72, bytes.data(), 1024) && api.net_relay_connect(aw, 72, 70, bytes.data(), 1024), "direct grant");
    check(api.net_relay_connect(cw, 73, 70, bytes.data(), 1024), "wrong peer has a copy of the other grant");
    check(api.net_relay_grant(sw, 73, bytes.data(), 1024) && api.net_relay_connect(bw, 73, 70, bytes.data(), 1024), "fallback grant");
    for (auto* world : {aw, cw})
        check(api.net_relay_udp(world, endpoint.data(), static_cast<std::uint32_t>(endpoint.size())), "use the advertised endpoint");
    check(api.net_relay_udp(bw, blocked.data(), static_cast<std::uint32_t>(blocked.size())), "try an unreachable endpoint");
    auto* direct = session_of(jage::scripting::world_of(aw))->transport_client();
    auto* fallback = session_of(jage::scripting::world_of(bw))->transport_client();
    auto* wrong = session_of(jage::scripting::world_of(cw))->transport_client();
    const auto start = session_of(jage::scripting::world_of(sw))->now();
    for (int tick = 1; tick <= 150; ++tick) {
        const auto now = start + tick * 33'333'333LL;
        wrong->update(now);
        direct->update(now);
        fallback->update(now);
        server->update(now);
        std::uint64_t id = 0;
        check(!api.net_relay_take(aw, &id, bytes.data(), 1200), "direct traffic bypasses the provider");
        while (const auto n = api.net_relay_take(bw, &id, bytes.data(), 1200)) {
            check(silent.send(plain.local_address(), std::span(bytes).first(n)), "copy the same request and payload to ordinary UDP");
            check(id == 70 && api.net_relay_feed(sw, 73, bytes.data(), n), "fallback retains the socket identity");
        }
        while (const auto n = api.net_relay_take(sw, &id, bytes.data(), 1200))
            check(id == 73 && api.net_relay_feed(bw, 70, bytes.data(), n), "only the blocked peer uses relay");
    }
    const auto udp_slot = direct->client_index();
    const auto relay_slot = fallback->client_index();
    check(server->connected(udp_slot) && server->client_id(udp_slot) == 72 &&
          server->connected(relay_slot) && server->client_id(relay_slot) == 73, "both ids admitted");
    check(server->stats().dropped_token > 0 && server->stats().dropped_decrypt > 0 &&
          server->stats().migrations == 0, "ordinary UDP cannot present a relay grant or migrate the session");
    check(api.net_relay_route(aw, 70) == 2 && api.net_relay_route(sw, 72) == 2 && api.net_relay_route(bw, 70) == 1, "direct and relay");
    check(api.net_relay_route(cw, 70) != 2, "the wrong id cannot bind a direct route");
    // Stop forwarding the relay queues while the direct socket still sends.
    fallback->update(start + 5'500'000'000LL);
    const auto sent = server->connection_stats(udp_slot).packets_sent;
    server->update(start + 6'000'000'000LL);
    check(server->connection_stats(udp_slot).packets_sent > sent, "host sent a direct packet during relay silence");
    check(api.net_relay_route(bw, 70) == 1 && api.net_relay_route(sw, 73) == 1, "both relay endpoints are live");
    // in steps: a gap between two updates is this process's stall and no silence
    for (std::int64_t s = 5'600'000'000LL; s <= 17'000'000'000LL; s += 200'000'000LL) fallback->update(start + s);
    check(fallback->last_reason() == net::DisconnectReason::Timeout && api.net_relay_route(bw, 70) == 0, "client timeout reaches provider");
    api.net_relay_revoke(sw, 72);
    check(!server->connected(udp_slot) && server->connected(relay_slot), "revocation closes only the direct peer");
    for (std::int64_t s = 6'200'000'000LL; s <= 17'000'000'000LL; s += 200'000'000LL) server->update(start + s);
    check(server->stats().timeouts == 1 && api.net_relay_route(sw, 73) == 0, "server loss reaches provider");
    for (auto* world : {a, b, c, host}) api.net_world_destroy(world);
}

namespace {
std::array<std::uint8_t, net::kConnectTokenBytes> token_of(const net::Address& at, std::uint64_t client_id, std::uint32_t silence_seconds) {
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    net::TokenRequest req;
    req.client_id = client_id;
    req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
    req.expire_seconds = jage::test::kNetworkBudgetSeconds;
    req.timeout_seconds = silence_seconds;
    req.servers = std::span<const net::Address>(&at, 1);
    req.key_id = kLocalKeyId;
    check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
    return token;
}

// The lines of one subsystem, or of all of them for "".
struct Said {
    std::string subsystem;
    std::mutex mutex;
    std::vector<std::string> lines;
    jage::core::DiagnosticSink before;
    void* before_user = nullptr;
    explicit Said(std::string_view of = "replication") : subsystem(of) {
        before = jage::core::diagnostic_sink(&before_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
            auto& said = *static_cast<Said*>(user);
            if (!said.subsystem.empty() && d.subsystem != said.subsystem) return;
            const std::lock_guard lock(said.mutex);
            said.lines.emplace_back(d.message);
        }, this);
    }
    ~Said() { jage::core::set_diagnostic_sink(before, before_user); }
    Said(const Said&) = delete;
    Said& operator=(const Said&) = delete;
    [[nodiscard]] int count(std::string_view text) const {
        return static_cast<int>(std::count_if(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; }));
    }
};

// A server and its client on one stepped clock over UDP, under the token's usual 10 s.
struct SteppedPair {
    std::int64_t now = 0;
    std::unique_ptr<Session> server, client;
    net::Address at;
    explicit SteppedPair(bool player_hosts = false, bool playing = true, const std::function<void(Session&)>& setup = {}) {
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = "silence";
        so.answer_while_standing = player_hosts;
        so.clock = [this] { return now; };
        server = std::make_unique<Session>(so);
        udp_server(*server, at);
        SessionOptions co;
        co.role = NetRole::Client;
        co.clock = [this] { return now; };
        client = std::make_unique<Session>(co);
        (void)player_prefab(*client);
        (void)flag_prefab(*client);
        if (setup) { setup(*server); setup(*client); }
        check(join(*client), "a client session joins");
        std::string error;
        check(client->connect_udp(token_of(at, 701, net::kSilenceSeconds), error), "the client connects: " + error);
        if (playing) check(step_until_in_game(*server, now, {client.get()}), "it is in game");
    }
    void server_alone(int seconds) {
        for (int i = 0; i < seconds * 10; ++i) server->update(now += 100'000'000);
    }
    [[nodiscard]] NetConnection connection() const { return *client->world().get_read<NetConnection>(client->client()->connection()); }
};
}  // namespace

namespace {
// The server's one connection: how long its client has stood or been away, below 0 while the client plays.
float client_stands(Session& server) {
    float seconds = -1;
    ecs::Query q(server.world(), ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetClientStanding>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (const NetClientStanding& s : v.get_read<NetClientStanding>()) seconds = s.seconds;
    });
    return seconds;
}
}  // namespace

// The client's main thread stands three times as long as its token allows silence; the keep-alive thread speaks for it and the game goes on.
JAGE_TEST(disconnect, a_client_whose_main_thread_stands_stays_connected_and_plays_on) {
    if (!jage::test::require_udp()) return;
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "standing";
    std::int64_t ahead = 0;  // the server's time runs ahead of the real one by this: its steps read their clock themselves
    so.clock = [&ahead] { return jage::platform::monotonic_ns() + ahead; };
    Session server(so);  // in no session registry: another process to the client
    net::Address at;
    udp_server(server, at);
    std::int64_t frame = jage::platform::monotonic_ns();
    Session client(fixed_rate_client(frame));
    (void)player_prefab(client);
    (void)flag_prefab(client);
    check(join(client), "a client session joins");
    std::string error;
    check(client.connect_udp(token_of(at, 700, net::kSilenceSeconds), error), "the client connects: " + error);
    const auto serve = [&] { server.update(jage::platform::monotonic_ns() + ahead); };
    const auto until = [&](const auto& done) {
        const std::int64_t end = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
        while (!done() && jage::platform::monotonic_ns() < end) {
            serve();
            frame += kFrame;
            client.update();
            jage::platform::sleep_ns(2'000'000);
        }
        return done();
    };
    check(until([&] { return in_game(client) && count<NetInGame>(server.world()) == 1; }), "it is in game");
    check(jage::test::hears(3 * net::kSilenceSeconds, ahead, [&] { return server.transport_server()->connection_stats(0).packets_received; }, serve), "the client's thread speaks on");
    check(server.transport_server()->client_count() == 1 && count<NetInGame>(server.world()) == 1, "the server kept the client that stood for 30 s under a timeout of 10 s");
    check(client_stands(server) > 15, "and shows since when it stands: " + std::to_string(client_stands(server)) + " s");
    const std::uint64_t name = jage::schema::intern("disconnect.flag.after").hash;
    server.world().get<NetActor>(server.server()->spawn(flag_type(), 0))->id.hash = name;
    check(until([&] { return flag_id(client.world()) == name || !in_game(client); }) && in_game(client), "the client goes on in the same connection and gets what came after");
}

// Without a thread to speak for it a silent client is dropped, and its next update reads why: the event, the component and one line.
JAGE_TEST(disconnect, a_client_dropped_for_silence_reads_the_reason_on_its_next_update) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair;
    SeenEvents seen;
    watch_events(*pair.client, seen);
    Said said;
    pair.server_alone(12);
    check(count<NetInGame>(pair.server->world()) == 0, "the server dropped the silent client");
    check(said.count("closed (timeout): nothing was heard from its client") == 1, "and said so once");
    pair.client->update(pair.now += kFrame);
    const NetConnection c = pair.connection();
    check(c.state == NetLinkState::Disconnected && c.reason == NetDisconnectReason::Timeout && !in_game(*pair.client), "one update later the client knows it");
    check(seen.order == "D" && seen.reason == NetDisconnectReason::Timeout, "the event its systems read names the reason: " + seen.order);
    check(said.count("was closed by the server (timeout)") == 1, "its log too");
}

// The snapshots that waited while this client's main thread stood are read in one frame, the one an earlier frame held among them: its
// own pause is no jitter of the route, so what it draws of the others afterwards is no older than before.
JAGE_TEST(disconnect, a_client_that_stood_shows_the_others_no_later_than_before) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair;
    const auto stats = [&] { return pair.client->client()->stats(); };
    // the most the loopback route itself shows in the frames since the last reset
    double jitter = 0, delay = 0;
    const auto both = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            pair.server->update(pair.now += kFrame);
            pair.client->update(pair.now);
            jitter = std::max(jitter, stats().jitter_ticks);
            delay = std::max(delay, stats().interpolation_ticks);
        }
    };
    // twice: the second standstill follows the first with one held snapshot between them
    for (int pause = 0; pause < 2; ++pause) {
        jitter = delay = 0;
        both(240);
        // the frame before the pause takes a snapshot and reads none: it is held with that frame's time
        bool held = false, first = true;
        for (const jage::test::HangDeadline wait; !held && wait.open(); first = false) {
            if (!first) pair.client->update(pair.now);
            pair.server->update(pair.now += kFrame);
            jage::platform::sleep_ns(2'000'000);
            pair.client->client()->take_arrivals();
            held = stats().held_bytes > 0;
        }
        check(held, "a snapshot is held when the pause begins");
        const double calm = jitter, shown = delay;
        const std::uint64_t taken = stats().snapshots;
        for (int i = 0; i < 300; ++i) {
            pair.server->update(pair.now += 100'000'000);
            pair.client->transport_client()->keep_alive(pair.now);
        }
        pair.client->update(pair.now += kFrame);
        both(1);
        std::printf("    %llu snapshots waited for 30 s; jitter at most %.2f ticks before, %.2f after, delay %.2f and %.2f ticks\n",
                    static_cast<unsigned long long>(stats().snapshots - taken), calm, stats().jitter_ticks, shown, stats().interpolation_ticks);
        check(in_game(*pair.client) && stats().snapshots - taken >= 32, "the newest snapshots waited for it");
        check(stats().jitter_ticks <= calm + 0.5 && stats().interpolation_ticks <= shown + 0.5, "the pause raises neither the jitter nor the delay");
        both(60);
        check(stats().jitter_ticks <= calm + 0.5 && stats().interpolation_ticks <= shown + 0.5, "nor does what follows");
    }
}

// What a standstill of this client held back may reach it a frame after its first one: that is its pause still. A route that stops
// under a client whose frames go on is jitter.
JAGE_TEST(disconnect, only_a_clients_own_standstill_is_no_jitter_of_the_route) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair;
    const auto both = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            pair.server->update(pair.now += kFrame);
            pair.client->update(pair.now);
        }
    };
    const auto stats = [&] { return pair.client->client()->stats(); };
    // the client reads what is on the way to it, so that the next frame brings nothing
    const auto alone = [&] {
        for (int i = 0; i < 4; ++i) {
            jage::platform::sleep_ns(2'000'000);
            pair.client->update(pair.now += kFrame);
        }
    };
    both(240);
    alone();
    const double jitter = stats().jitter_ticks;
    std::uint64_t taken = stats().snapshots;
    pair.client->update(pair.now += 2'000'000'000);
    check(stats().snapshots == taken, "the first frame after the standstill reads no snapshot");
    for (int i = 0; i < 6; ++i) {
        pair.server->update(pair.now += kFrame);
        jage::platform::sleep_ns(2'000'000);
    }
    pair.client->update(pair.now);
    const double late = stats().jitter_ticks;
    check(stats().snapshots - taken >= 2, "the next one reads several");
    check(late <= jitter + 0.5, "which is this client's pause: " + std::to_string(jitter) + " ticks before, " + std::to_string(late) + " after");
    both(240);
    alone();
    const double calm = stats().jitter_ticks;
    taken = stats().snapshots;
    for (int i = 0; i < 60; ++i) pair.client->update(pair.now += kFrame);
    check(stats().snapshots == taken, "the route stops for a second while the client's frames go on");
    double stopped = 0;
    for (int i = 0; i < 4; ++i) {
        both(1);
        stopped = std::max(stopped, stats().jitter_ticks);
    }
    check(stopped > calm + 0.5, "that is jitter: " + std::to_string(calm) + " ticks before, " + std::to_string(stopped) + " after");
}

// A phone app in the background says so before the system stops it: the server waits for it, a dedicated one for a shorter time than a player
// who hosts, and tells it when it was away for too long.
JAGE_TEST(disconnect, a_suspended_client_is_waited_for_and_told_when_it_was_away_too_long) {
    if (!jage::test::require_udp()) return;
    {
        SteppedPair hosted(true);
        hosted.client->transport_client()->set_away(true);
        hosted.server_alone(static_cast<int>(net::kAwaySeconds) - 5);
        check(count<NetInGame>(hosted.server->world()) == 1, "a player who hosts waits for his guest");
        hosted.server_alone(10);
        check(count<NetInGame>(hosted.server->world()) == 0, "up to kAwaySeconds");
    }
    SteppedPair pair;
    jage::platform::backend::set_application_suspended(true);
    pair.server_alone(static_cast<int>(net::kServerAwaySeconds) - 5);
    jage::platform::backend::set_application_suspended(false);
    check(count<NetInGame>(pair.server->world()) == 1, "15 s in the background keep the connection");
    for (int i = 0; i < 60; ++i) {
        pair.server->update(pair.now += kFrame);
        pair.client->update(pair.now);
    }
    check(pair.connection().state == NetLinkState::Connected && in_game(*pair.client), "it plays on");
    jage::platform::backend::set_application_suspended(true);
    pair.server_alone(static_cast<int>(net::kServerAwaySeconds) + 5);
    jage::platform::backend::set_application_suspended(false);
    check(count<NetInGame>(pair.server->world()) == 0, "longer than kServerAwaySeconds is a loss");
    pair.client->update(pair.now += kFrame);
    check(pair.connection().state == NetLinkState::Disconnected && pair.connection().reason == NetDisconnectReason::Timeout, "and the client reads it at once");
}

// The server's connection shows within a second that its client stands or is away, and that it plays again after one update of the client.
JAGE_TEST(disconnect, the_server_shows_a_client_that_stands_until_its_next_update) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair;
    const auto server_runs = [&](bool thread, int ms, const auto& done) {
        const std::int64_t begin = pair.now;
        while (!done() && pair.now - begin < ms * 1'000'000LL) {
            pair.now += 10'000'000;
            const std::int64_t stood = pair.now - begin;
            if (thread && stood > 250'000'000 && stood % 100'000'000 == 0) pair.client->transport_client()->keep_alive(pair.now);  // as KeepAlive calls it
            jage::platform::sleep_ns(1'000'000);
            pair.server->update(pair.now);
        }
        return pair.now - begin;
    };
    const auto stands = [&] { return client_stands(*pair.server); };
    for (const bool away : {false, true}) {
        const char* what = away ? "away" : "standing";
        check(stands() < 0, std::string("a client that plays shows nothing before it is ") + what);
        if (away) jage::platform::backend::set_application_suspended(true);
        const std::int64_t seen = server_runs(!away, 2'000, [&] { return stands() >= 0; });
        check(stands() >= 0 && seen < 1'000'000'000, std::string(what) + " is shown after " + std::to_string(seen / 1'000'000) + " ms");
        (void)server_runs(!away, 5'000, [] { return false; });
        check(stands() > 4.5f && stands() < 5.5f, std::string("the seconds count: ") + std::to_string(stands()));
        if (away) jage::platform::backend::set_application_suspended(false);
        pair.client->update(pair.now);
        const std::int64_t back = server_runs(false, 1'000, [&] { return stands() < 0; });
        check(stands() < 0 && count<NetInGame>(pair.server->world()) == 1, std::string("one update of the client ends it: ") + std::to_string(back / 1'000'000) + " ms after it");
        for (int i = 0; i < 60; ++i) {
            pair.server->update(pair.now += kFrame);
            pair.client->update(pair.now);
        }
    }
}

// A player hosts, his own client in the same process, and his main thread stands three times as long as the token allows silence. His guest
// reads it, waits in place, and goes on in the same connection without a step played fast. A server that is no player's host is given up.
JAGE_TEST(disconnect, the_guest_of_a_host_that_stands_waits_and_plays_on) {
    if (!jage::test::require_udp()) return;
    for (const bool player : {true, false}) {
        net::LoopbackHub hub;
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = "standing host";
        so.answer_while_standing = player;
        Session host(so);  // in no session registry: another process to the guest
        net::Address at;
        udp_server(host, at);
        check(host.listen_loopback(hub, 1), "the host's own player joins in the process");
        std::int64_t ahead = 0;
        SessionOptions co, go;
        co.role = go.role = NetRole::Client;
        go.clock = [&ahead] { return jage::platform::monotonic_ns() + ahead; };
        Session own(co), guest(go);
        for (Session* s : {&own, &guest}) {
            (void)player_prefab(*s);
            (void)flag_prefab(*s);
            check(join(*s), "a client session joins");
        }
        std::string error;
        check(own.connect(token_of(net::Address::local(1), 801, net::kSilenceSeconds), std::make_unique<net::LoopbackLink>(hub, 7)), "the host's own client connects");
        check(guest.connect_udp(token_of(at, 802, net::kSilenceSeconds), error), "the guest connects: " + error);
        SeenEvents seen;
        watch_events(guest, seen);
        std::uint64_t longest = 0;  // the most steps of one frame
        const auto play = [&] {
            const std::uint64_t steps = guest.steps();
            guest.update();
            longest = std::max(longest, guest.steps() - steps);
        };
        const auto until = [&](std::int64_t ns, const auto& done) {
            const std::int64_t end = jage::platform::monotonic_ns() + ns;
            while (!done() && jage::platform::monotonic_ns() < end) {
                host.update();
                own.update();
                play();
                jage::platform::sleep_ns(2'000'000);
            }
            return done();
        };
        const auto connection = [&] { return guest.client()->connection(); };
        check(until(jage::test::kNetworkBudgetNs, [&] { return in_game(guest) && in_game(own) && count<NetInGame>(host.world()) == 2; }), "both are in game");
        (void)until(1'000'000'000, [] { return false; });
        const std::int32_t id = guest.world().get_read<NetConnectionId>(connection())->value;
        Said said;
        const std::uint64_t before = guest.steps();
        if (!player) {
            for (int i = 0; i < 60; ++i, ahead += 250'000'000) play();
            check(seen.order.ends_with("D") && seen.reason == NetDisconnectReason::Timeout, "a dedicated server that stands is a loss as before: " + seen.order);
            continue;
        }
        check(jage::test::hears(3 * net::kSilenceSeconds, ahead, [&] { return guest.transport_client()->connection_stats().packets_received; }, play), "the host's thread speaks on");
        const NetServerStanding* standing = guest.world().get_read<NetServerStanding>(connection());
        check(in_game(guest) && host.transport_server()->client_count() == 2, "the host kept its guest and its own player");
        check(seen.order.ends_with("S") && standing != nullptr && standing->seconds > 15, "the event and the component say that the host stands: " + seen.order);
        const int waits = said.count("waits for the server");
        check(waits >= 1, "one line says it");
        check(guest.steps() - before < 120, "the guest's clock stands with the host's: " + std::to_string(guest.steps() - before) + " steps in 30 s");
        longest = 0;
        const std::uint64_t back = guest.steps();
        const std::int64_t back_ns = jage::platform::monotonic_ns();
        const std::uint64_t name = jage::schema::intern("disconnect.flag.host").hash;
        host.world().get<NetActor>(host.server()->spawn(flag_type(), 0))->id.hash = name;
        check(until(jage::test::kNetworkBudgetNs, [&] { return flag_id(guest.world()) == name || !in_game(guest); }) && in_game(guest) && in_game(own), "both go on and get what came after");
        (void)until(1'000'000'000, [] { return false; });
        check(seen.order.ends_with("SR") && guest.world().get_read<NetServerStanding>(connection()) == nullptr, "event and component say that he is back: " + seen.order);
        check(said.count("goes on: the server takes steps again after") == said.count("waits for the server"), "and one line");
        check(guest.world().get_read<NetConnectionId>(connection())->value == id, "in the same connection");
        std::printf("    the guest took %llu steps in the 30 s, %llu since, %llu in one frame at most, %llu skipped\n", static_cast<unsigned long long>(back - before),
                    static_cast<unsigned long long>(guest.steps() - back), static_cast<unsigned long long>(longest), static_cast<unsigned long long>(guest.client()->stats().skipped_ticks));
        const auto owed = static_cast<std::uint64_t>((jage::platform::monotonic_ns() - back_ns) / 33'333'333);
        check(guest.steps() - back <= owed + 8, "no step of the time between is played fast");
    }
}

// A LAN host over UDP: a join by the code it shows, each other answer as its own state, a code that changed, and a port that is taken.
JAGE_TEST(hosting, a_lan_session_is_joined_by_its_code_and_a_join_that_ends_says_why) {
    if (!jage::test::require_udp()) return;
    const jage::jobs::ScopedStart pool(4);  // the client asks beside the thread that updates the host
    Said said("");
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "lan harbour";
    so.max_clients = 1;
    so.lan = true;
    so.lan_config.discovery_port = 0;
    so.lan_config.join_code = 424242;
    so.lan_config.rotate_after = 2;
    so.lan_config.refusal_backoff_ns = 1'000'000;
    Session host(so);  // in no session registry: another process to its guests
    net::Address at;
    udp_server(host, at);
    check(host.lan() != nullptr && host.lan()->game_address() == at, "the listening address is the LAN host's");
    if (host.lan() == nullptr) return;
    const net::Address search = net::Address::ipv4(127, 0, 0, 1, host.lan()->discovery_port());
    SessionOptions co;
    co.role = NetRole::Client;
    co.lan_ask_ms = 3'000;
    SessionOptions other = co;
    other.protocol_id += 1;
    Session guest(co), late(co), newer(other);
    for (Session* s : {&guest, &late, &newer}) {
        (void)player_prefab(*s);
        (void)flag_prefab(*s);
        check(join(*s) && s->lan_join() == LanJoinState::None, "a client session joins");
    }
    int updates = 0;
    const auto asks = [&](Session& c, const net::Address& to, std::uint32_t code) {
        std::string error;
        check(c.join_lan(to, code, error), "the join starts: " + error);
        updates = 0;
        for (const std::int64_t end = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
             (c.lan_join() == LanJoinState::Asking || c.lan_join() == LanJoinState::Connecting) && jage::platform::monotonic_ns() < end; ++updates) {
            host.update();
            c.update();
            jage::platform::sleep_ns(1'000'000);
        }
        return c.lan_join();
    };
    check(asks(newer, search, 424242) == LanJoinState::OtherVersion, "another protocol number");
    check(asks(guest, search, 424243) == LanJoinState::WrongCode && !in_game(guest), "a wrong code");
    check(asks(guest, search, 424243) == LanJoinState::WrongCode && host.lan()->join_code() != 424242, "after wrong ones the host has a new code");
    check(asks(guest, search, 424242) == LanJoinState::WrongCode, "the code of before lets nobody in");
    jage::platform::UdpSocket silent;
    check(silent.open([] {
        jage::platform::SocketAddress own;
        (void)net::Address::ipv4(127, 0, 0, 1, 0).to(own);
        return own;
    }()), "a port that never answers");
    check(asks(guest, net::Address::ipv4(127, 0, 0, 1, silent.local_address().port), 424242) == LanJoinState::NoAnswer && updates > 20, "nobody answers, and the updates went on: " + std::to_string(updates));
    check(asks(guest, search, host.lan()->join_code()) == LanJoinState::Joined && in_game(guest), "the new code lets the guest in");
    check(asks(late, search, host.lan()->join_code()) == LanJoinState::Full && !in_game(late), "the next one finds it full");
    check(said.count("it refused the join code") == 3 && said.count("another protocol version") == 1 && said.count("does not answer") == 1 && said.count("it is full") == 1, "the log tells them apart");
    check(said.count("424242") == 0 && said.count("424243") == 0 && said.count(std::to_string(host.lan()->join_code())) == 0, "and holds no code");
    SessionOptions taken = so;
    taken.name = "second harbour";
    taken.lan_config.discovery_port = host.lan()->discovery_port();
    Session second(taken);
    std::string error;
    check(jage::replication::host(second, "second harbour") && !second.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error) && error.find("discovery port") != std::string::npos, "a taken port is an answer: " + error);
    second.update();
    guest.disconnect();
    check(guest.lan_join() == LanJoinState::None, "a disconnect ends the join");
}

// The guest asks before the host listens, and the host's thread then stands: the guest asks on, is let in meanwhile and is in the game once the host runs.
JAGE_TEST(hosting, a_lan_host_that_listens_late_and_stands_lets_its_guest_in) {
    if (!jage::test::require_udp()) return;
    const jage::jobs::ScopedStart pool(4);
    Said said("");
    SessionOptions co;
    co.role = NetRole::Client;
    Session guest(co);
    (void)player_prefab(guest);
    (void)flag_prefab(guest);
    check(join(guest), "a client session joins");
    jage::platform::UdpSocket silent;
    check(silent.open([] {
        jage::platform::SocketAddress own;
        (void)net::Address::ipv4(127, 0, 0, 1, 0).to(own);
        return own;
    }()), "a port that does not answer yet");
    const net::Address search = net::Address::ipv4(127, 0, 0, 1, silent.local_address().port);
    std::string error;
    const auto asks = [&] { check(guest.join_lan(search, 424242, error) && guest.lan_join() == LanJoinState::Asking, "the join starts: " + error); };
    const auto run = [&](std::int64_t ns, const auto& done) {
        for (const std::int64_t end = jage::platform::monotonic_ns() + ns; !done() && jage::platform::monotonic_ns() < end; jage::platform::sleep_ns(1'000'000)) guest.update();
    };
    asks();
    run(100'000'000, [] { return false; });
    guest.disconnect();
    check(guest.lan_join() == LanJoinState::None, "a join given up while it asks has ended in the same call");
    run(300'000'000, [] { return false; });
    check(guest.lan_join() == LanJoinState::None && said.count("does not answer") == 0, "and nothing comes after it");
    asks();
    run(2'000'000'000, [] { return false; });
    check(guest.lan_join() == LanJoinState::Asking, "the guest asks on while nobody listens");
    silent.close();
    SessionOptions so;
    so.role = NetRole::Server;
    so.name = "late harbour";
    so.lan = true;
    so.lan_config.discovery_port = search.port;
    so.lan_config.join_code = 424242;
    auto host = std::make_unique<Session>(so);  // in no session registry: another process to its guest
    net::Address at;
    udp_server(*host, at);
    if (host->lan() == nullptr) return;
    // no update of the host for 3 s, nor before the guest has its answer
    const std::int64_t listens = jage::platform::monotonic_ns();
    run(jage::test::kNetworkBudgetNs, [&] {
        if (guest.lan_join() == LanJoinState::Waits) asks();  // the loopback held the exchange up
        return guest.lan_join() != LanJoinState::Asking && jage::platform::monotonic_ns() >= listens + 3'000'000'000;
    });
    check(guest.lan_join() == LanJoinState::Connecting && host->lan()->joins() >= 1, "it is let in while the host stands");
    run(jage::test::kNetworkBudgetNs, [&] {
        host->update();
        return guest.lan_join() != LanJoinState::Connecting;
    });
    check(guest.lan_join() == LanJoinState::Joined && in_game(guest), "and is in the game once the host runs");
    // a host that ends while another guest asks
    co.lan_ask_ms = 2'000;
    Session late(co);
    (void)player_prefab(late);
    (void)flag_prefab(late);
    check(join(late) && late.join_lan(search, 424242, error), "another guest asks: " + error);
    late.update();
    host.reset();
    for (const std::int64_t end = jage::platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
         (late.lan_join() == LanJoinState::Asking || late.lan_join() == LanJoinState::Connecting) && jage::platform::monotonic_ns() < end; jage::platform::sleep_ns(1'000'000)) late.update();
    check((late.lan_join() == LanJoinState::NoAnswer || late.lan_join() == LanJoinState::Waits) && !in_game(late), "nobody gets into a host that ended");
}

// The host's phone stopped the app: his guest waits past the token's timeout and is told as for a host that stands.
JAGE_TEST(disconnect, the_guest_of_a_suspended_host_waits) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair(true);
    SeenEvents seen;
    watch_events(*pair.client, seen);
    pair.server->transport_server()->set_away(true);
    for (int i = 0; i < 40 * 30; ++i) pair.client->update(pair.now += kFrame);
    check(pair.connection().state == NetLinkState::Connected && in_game(*pair.client), "40 s in the background keep the connection");
    check(seen.order == "S" && pair.client->world().get_read<NetServerStanding>(pair.client->client()->connection()) != nullptr, "the guest knows it: " + seen.order);
    pair.server->transport_server()->set_away(false);
    for (int i = 0; i < 60; ++i) {
        pair.server->update(pair.now += kFrame);
        pair.client->update(pair.now);
    }
    check(seen.order == "SR" && count<NetInGame>(pair.server->world()) == 1 && in_game(*pair.client), "and that he is back: " + seen.order);
    jage::platform::backend::set_application_suspended(true);
    for (int i = 0; i < 40; ++i) pair.client->update(pair.now += kFrame);
    check(pair.client->transport_client()->server_stood_ns() > 0, "the system's own notice reaches the guests");
    jage::platform::backend::set_application_suspended(false);
}

namespace {
std::vector<std::uint64_t> flag_names(ecs::World& w) {
    std::vector<std::uint64_t> names;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetActor>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (const NetActor& a : v.get_read<NetActor>())
            if (a.kind == NetActorKind::Npc) names.push_back(a.id.hash);
    });
    std::sort(names.begin(), names.end());
    return names;
}

// How the client of a Churn spends the time: it plays, its main thread stands under its keep-alive thread, or it runs its receive group alone.
enum class ClientDoes { Plays, Stands, Receives };

// A server whose flags come and go ten a second, each for a second: `seconds` of it.
struct Churn {
    SteppedPair& pair;
    std::deque<std::pair<ecs::Entity, std::int64_t>> flags{};
    std::uint64_t next = 1;
    void run(int seconds, ClientDoes client) {
        for (int i = 0; i < seconds * 60; ++i) {
            pair.now += kFrame;
            if (i % 6 == 0) {
                const ecs::Entity flag = pair.server->server()->spawn(flag_type(), 0);
                pair.server->world().get<NetActor>(flag)->id.hash = next++;
                flags.emplace_back(flag, pair.now + 1'000'000'000);
            }
            while (!flags.empty() && flags.front().second <= pair.now) {
                pair.server->world().destroy(flags.front().first);
                flags.pop_front();
            }
            pair.server->update(pair.now);
            if (client == ClientDoes::Plays) pair.client->update(pair.now);
            else if (client == ClientDoes::Receives) pair.client->update_transport(pair.now);
            else if (i % 6 == 0) pair.client->transport_client()->keep_alive(pair.now);  // as KeepAlive calls it
        }
    }
};
// The silence the pair's token allows its connection, in seconds: the time after which a client that acknowledges nothing is out of sending.
constexpr int kAllowed = static_cast<int>(net::kSilenceSeconds);
}  // namespace

// A client keeps its connection and acknowledges no snapshot for two minutes while ghosts come and go: within the silence its connection
// allows it stays in sending, then the server gives its ghosts up, so the ghost table grows by what spawned until then and no further.
JAGE_TEST(disconnect, a_client_that_acknowledges_nothing_is_taken_out_of_sending) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair;
    Churn churn{pair, {}};
    churn.run(3, ClientDoes::Plays);
    const auto stats = [&] { return pair.server->server()->stats(); };
    const std::uint64_t slots = stats().ghost_slots, living = stats().ghosts;
    check(stats().out_of_sending == 0 && living >= 10, "a client that plays is sent to");
    churn.run(kAllowed - 2, ClientDoes::Stands);
    check(stats().out_of_sending == 0 && stats().taken_out == 0, "it stays in sending for as long as its connection may be silent");
    churn.run(5, ClientDoes::Stands);
    const std::uint64_t grown = stats().ghost_slots;
    churn.run(110, ClientDoes::Stands);
    std::printf("    %llu ghosts live, the table holds %llu slots after 1200 spawns for a client that acknowledged none (%llu before, %llu after %d s)\n",
                static_cast<unsigned long long>(stats().ghosts), static_cast<unsigned long long>(stats().ghost_slots), static_cast<unsigned long long>(slots),
                static_cast<unsigned long long>(grown), kAllowed + 3);
    check(stats().out_of_sending == 1 && stats().taken_out == 1, "the connection is out of sending");
    // ten spawns a second until it is taken out, and a second for the despawns under way
    check(grown <= slots + 10 * (static_cast<std::uint64_t>(kAllowed) + 1), "the table grew by what spawned until then");
    check(stats().ghost_slots == grown, "and by nothing in the 110 s after");
    check(count<NetInGame>(pair.server->world()) == 1, "and the client keeps its connection and its place in the game");
}

// A client that stood for a minute plays on: what it held leaves, what lives comes anew, nothing twice and nothing left over.
JAGE_TEST(disconnect, a_client_that_stood_for_a_minute_starts_anew) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair;
    Churn churn{pair, {}};
    for (std::uint64_t name = 1'000'001; name <= 1'000'005; ++name) pair.server->world().get<NetActor>(pair.server->server()->spawn(flag_type(), 0))->id.hash = name;
    churn.run(3, ClientDoes::Plays);
    check(flag_names(pair.client->world()).size() >= 10, "the client plays and has the flags");
    churn.run(60, ClientDoes::Stands);
    check(pair.server->server()->stats().out_of_sending == 1, "after a minute of standing it is out of sending");
    churn.run(5, ClientDoes::Plays);
    const std::vector<std::uint64_t> there = flag_names(pair.server->world()), here = flag_names(pair.client->world());
    std::printf("    the server has %zu flags, the client %zu after its return\n", there.size(), here.size());
    check(in_game(*pair.client) && pair.server->server()->stats().out_of_sending == 0 && pair.server->server()->stats().taken_out == 1, "it plays on in the same connection");
    const auto missing = std::count_if(there.begin(), there.end(), [&](std::uint64_t n) { return !std::binary_search(here.begin(), here.end(), n); });
    const auto left = std::count_if(here.begin(), here.end(), [&](std::uint64_t n) { return !std::binary_search(there.begin(), there.end(), n) && n + 12 < churn.next; });
    check(std::adjacent_find(here.begin(), here.end()) == here.end(), "no flag is there twice");
    check(missing <= 2 && left == 0, std::to_string(missing) + " of the server's flags are missing and " + std::to_string(left) + " old ones are left over");
    check(std::includes(here.begin(), here.end(), there.begin(), there.begin() + 5), "the five that stood all the time are there");
    check(count<jage::scene::Transform>(pair.client->world()) == here.size() + 1, "and its own player once");
}

// The presses a client made before it stood count once: its commands of the body it still has go on from the same total when it is back.
JAGE_TEST(disconnect, presses_from_before_a_client_stood_do_not_happen_again) {
    if (!jage::test::require_udp()) return;
    struct Presser {
        ecs::Entity body{};
        int ticks = 0;
        std::uint32_t taken = 0, most = 0;
    } server_side, client_side;
    check(register_input(ecs::type_id<CharacterCommand>()), "a character's command is an input");
    SteppedPair pair(false, true, [](Session& s) {
        const ecs::Entity e = s.world().create<jage::scene::Transform, CharacterCommand, NetAutoCommandTarget, NetOwner>();
        const GhostConfig config{.name = "hosting.presser", .mode = NetGhostMode::OwnerPredicted};
        check(s.server() != nullptr ? s.server()->register_prefab(e, config) : s.client()->register_prefab(e, config), "the presser is a ghost type");
    });
    const auto step = [](Session& s, jage::sim::Group group, Presser& p, void (*fn)(ecs::World&, const jage::sim::Tick&, void*)) {
        jage::sim::System system;
        system.name = "hosting.test.presses";
        system.group = group;
        system.main = fn;
        system.user = &p;
        (void)s.simulation().add(std::move(system));
    };
    step(*pair.server, jage::sim::Group::Simulation, server_side, [](ecs::World& w, const jage::sim::Tick&, void* user) {
        auto& p = *static_cast<Presser*>(user);
        if (!w.alive(p.body)) return;
        const std::uint32_t n = w.get_read<CharacterCommand>(p.body)->jump.count;
        p.taken += n;
        p.most = std::max(p.most, n);
    });
    step(*pair.client, jage::sim::Group::Input, client_side, [](ecs::World& w, const jage::sim::Tick&, void* user) {
        auto& p = *static_cast<Presser*>(user);
        ecs::Query own(w, ecs::QueryDesc{{ecs::type_id<CharacterCommand>(), ecs::type_id<NetOwnedLocally>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        for (auto& chunk : own.chunks())
            for (const ecs::Entity e : chunk.entities()) w.get<CharacterCommand>(e)->jump.count = ++p.ticks % 10 == 0 && p.taken < 5 ? (++p.taken, 1u) : 0u;
    });
    ecs::Query connections(pair.server->world(), ecs::QueryDesc{{ecs::type_id<NetConnectionId>(), ecs::type_id<NetInGame>()}, {}, {}, {}, false});
    std::int32_t connection = 0;
    connections.each_chunk([&](ecs::ChunkView& v) { connection = v.get_read<NetConnectionId>()[0].value; });
    server_side.body = pair.server->server()->spawn(jage::core::fnv1a64("hosting.presser") & ~(std::uint64_t{1} << 63), connection);
    check(server_side.body.valid(), "the player has a presser");
    Churn churn{pair, {}};
    churn.run(3, ClientDoes::Plays);
    const std::uint32_t before = server_side.taken;
    check(client_side.taken == 5 && before == 5, "five presses, taken once each: " + std::to_string(before));
    churn.run(kAllowed + 3, ClientDoes::Stands);
    check(pair.server->server()->stats().out_of_sending == 1, "the client stood until it was out of sending");
    churn.run(5, ClientDoes::Plays);
    std::printf("    %u presses made, %u taken by the server before the client stood, %u after it is back, at most %u in a tick\n", client_side.taken, before, server_side.taken, server_side.most);
    check(pair.server->server()->stats().out_of_sending == 0 && in_game(*pair.client), "it plays on");
    check(server_side.taken == 5 && server_side.most == 1, "and none of its presses happens again");
    client_side.taken = 4;
    churn.run(1, ClientDoes::Plays);
    check(server_side.taken == 6, "the first press on the body it has now counts: " + std::to_string(server_side.taken));
}

// A client in the game whose packets come and whose acknowledgements stay out from the beginning: it is taken out like any other, gets no
// snapshot from then on, and its first command message, which carries its first acknowledgement, lets it join as a client does that comes in.
JAGE_TEST(disconnect, a_client_that_never_acknowledged_is_taken_out_and_joins_when_it_is_heard) {
    if (!jage::test::require_udp()) return;
    SteppedPair pair(false, false);
    Churn churn{pair, {}};
    // the server's update comes last: it takes the client into the game, and the client reads nothing of what follows
    (void)jage::test::step_real_until(pair.now, [&](std::int64_t at) { pair.client->update(at); pair.server->update(at); }, [&] { return count<NetInGame>(pair.server->world()) == 1; });
    const auto stats = [&] { return pair.server->server()->stats(); };
    check(count<NetInGame>(pair.server->world()) == 1 && pair.client->client()->stats().snapshots == 0, "the client is in the game and has read no snapshot");
    churn.run(kAllowed - 2, ClientDoes::Receives);
    check(pair.client->transport_client()->state() == net::ClientState::Connected && stats().taken_out == 0, "its packets keep the connection, and it stays in sending that long");
    churn.run(5, ClientDoes::Receives);
    check(stats().out_of_sending == 1 && stats().taken_out == 1, "after the silence its connection allows it is out of sending");
    const std::uint64_t sent = stats().snapshots, slots = stats().ghost_slots;
    churn.run(20, ClientDoes::Receives);
    check(stats().snapshots == sent && stats().ghost_slots == slots, "it gets no snapshot, and the table does not grow");
    check(pair.server->transport_server()->client_count() == 1 && count<NetInGame>(pair.server->world()) == 1, "the connection stays, with its place in the game");
    churn.run(5, ClientDoes::Plays);
    const std::vector<std::uint64_t> there = flag_names(pair.server->world()), here = flag_names(pair.client->world());
    std::printf("    the server has %zu flags, the client %zu after its first acknowledgement\n", there.size(), here.size());
    check(in_game(*pair.client) && stats().out_of_sending == 0 && stats().taken_out == 1, "its first command message brings it into sending");
    const auto missing = std::count_if(there.begin(), there.end(), [&](std::uint64_t n) { return !std::binary_search(here.begin(), here.end(), n); });
    const auto left = std::count_if(here.begin(), here.end(), [&](std::uint64_t n) { return !std::binary_search(there.begin(), there.end(), n) && n + 12 < churn.next; });
    check(std::adjacent_find(here.begin(), here.end()) == here.end(), "no flag is there twice");
    check(missing <= 2 && left == 0, std::to_string(missing) + " of the server's flags are missing and " + std::to_string(left) + " old ones are left over");
    check(count<jage::scene::Transform>(pair.client->world()) == here.size() + 1, "and its own player once");
}

// Two seconds of round trip and a fifth of the packets lost: slow, but every snapshot that arrives is acknowledged, so it stays in sending.
JAGE_TEST(disconnect, a_slow_honest_client_is_never_taken_out_of_sending) {
    Rig rig;
    rig.run(180);
    net::SimProfile slow;
    slow.latency_ms = 1000;
    slow.loss = 0.2;
    check(rig.local.set_profile(0, slow, slow), "the link gets two seconds of round trip and 20 % loss");
    std::uint64_t out = 0;
    for (int second = 0; second < 90; ++second) {
        rig.run(60);
        out += rig.local.server().server()->stats().out_of_sending;
    }
    check(in_game(rig.client()), "the client plays");
    check(out == 0 && rig.local.server().server()->stats().taken_out == 0, "and was never out of sending");
}

// Same-process connect_udp, switch_server, net_connect_token and net_switch_server use the in-process link with no real time passing.
JAGE_TEST(hosting, same_process_connect_token_and_switch_server_use_in_process_link_without_real_time) {
    const NetClockGuard guard;
    constexpr std::int64_t kTick = 1'000'000'000 / 30;

    // C++ registered sessions: connect_udp and switch_server to same-process UDP servers complete within stepped frames with no sleep.
    {
        std::int64_t now = 1'000'000'000;
        auto make_server = [&](const char* name) {
            SessionOptions so;
            so.role = NetRole::Server;
            so.name = name;
            so.clock = [&now] { return now; };
            so.real_clock_beyond_process = true;
            const std::uint64_t id = register_session(std::make_unique<Session>(so));
            Session& s = *find_session(id);
            net::Address at;
            udp_server(s, at);
            return std::pair{id, at};
        };
        const auto [sa_id, at_a] = make_server("inproc.cpp.a");
        const auto [sb_id, at_b] = make_server("inproc.cpp.b");
        Session& sa = *find_session(sa_id);
        Session& sb = *find_session(sb_id);

        SessionOptions co;
        co.role = NetRole::Client;
        co.name = "inproc.cpp.c";
        co.clock = [&now] { return now; };
        co.real_clock_beyond_process = true;
        const std::uint64_t c_id = register_session(std::make_unique<Session>(co));
        Session& client = *find_session(c_id);
        (void)player_prefab(client);
        check(join(client), "cpp client joins");

        std::string error;
        check(client.connect_udp(token_for(at_a, 710), error), "cpp connect_udp to server A: " + error);
        check(client.link() != nullptr && client.link()->local_address().kind == net::Address::Kind::Local,
              "cpp connect_udp to same-process server uses in-process link");
        for (int i = 0; i < 16 && !in_game(client); ++i) {
            now += kTick;
            sa.update();
            client.update();
        }
        check(in_game(client), "cpp connect_udp reaches in-game within stepped frames with no real time");
        check(!client.beyond_process() && !sa.beyond_process(), "cpp in-process pair keeps the stepped clock");
        check(sa.transport_server()->client_count() == 1, "server A holds 1 client");

        check(client.switch_server(token_for(at_b, 711), error), "cpp switch_server to server B: " + error);
        check(client.link() != nullptr && client.link()->local_address().kind == net::Address::Kind::Local,
              "cpp switch_server to same-process server uses in-process link");
        auto stand_ins = [&] {
            ecs::Query q(client.world(), ecs::QueryDesc{{ecs::type_id<NetStandIn>()}, {}, {}, {}, false});
            return q.entity_count();
        };
        for (int i = 0; i < 16 && (stand_ins() != 0 || sb.transport_server()->client_count() == 0); ++i) {
            now += kTick;
            sa.update();
            sb.update();
            client.update();
        }
        check(in_game(client) && stand_ins() == 0, "cpp switch_server completes and clears stand-ins within stepped frames");
        check(sa.transport_server()->client_count() == 0, "server A dropped switched-away client immediately");
        check(sb.transport_server()->client_count() == 1, "server B admitted switched client");
        check(!client.beyond_process() && !sb.beyond_process(), "switched in-process pair keeps the stepped clock");

        // An unregistered session represents another process and keeps real UDP.
        SessionOptions eo;
        eo.role = NetRole::Client;
        Session external(eo);
        check(external.connect_udp(token_for(at_b, 712), error), "unregistered external client connects over UDP: " + error);
        check(external.link() != nullptr && external.link()->local_address().kind == net::Address::Kind::IPv4,
              "unregistered external client keeps real UDP link");
        external.disconnect();

        (void)destroy_session(c_id);
        (void)destroy_session(sb_id);
        (void)destroy_session(sa_id);
    }

    // C# ABI net_connect_token and net_switch_server: in-process link and completion within stepped frames with no sleep.
    {
        const JageApi& api = jage::scripting::api();
        JageSim* sa_sim = api.net_world_create(1, "inproc.abi.a", 12, 30);
        JageSim* sb_sim = api.net_world_create(1, "inproc.abi.b", 12, 30);
        JageSim* c_sim = api.net_world_create(2, "inproc.abi.c", 12, 30);
        check(sa_sim != nullptr && sb_sim != nullptr && c_sim != nullptr, "ABI worlds created");
        JageWorld* saw = api.sim_world(sa_sim);
        JageWorld* sbw = api.sim_world(sb_sim);
        JageWorld* cw = api.sim_world(c_sim);
        const std::string_view bind = "udp://127.0.0.1:0";
        const std::uint32_t port_a = api.net_listen(saw, bind.data(), static_cast<std::uint32_t>(bind.size()));
        const std::uint32_t port_b = api.net_listen(sbw, bind.data(), static_cast<std::uint32_t>(bind.size()));
        check(port_a != 0 && port_b != 0, "both ABI UDP servers listen");

        Session* sa = session_of(jage::scripting::world_of(saw));
        Session* sb = session_of(jage::scripting::world_of(sbw));
        Session* client = session_of(jage::scripting::world_of(cw));
        check(sa != nullptr && sb != nullptr && client != nullptr, "ABI sessions found");
        check(host(*sa, "abi.a") && host(*sb, "abi.b") && join(*client), "ABI sessions host and join");
        (void)player_prefab(*sa);
        (void)player_prefab(*sb);
        (void)player_prefab(*client);

        const auto tok_a = token_for(net::Address::ipv4(127, 0, 0, 1, static_cast<std::uint16_t>(port_a)), 720);
        const auto tok_b = token_for(net::Address::ipv4(127, 0, 0, 1, static_cast<std::uint16_t>(port_b)), 721);
        check(api.net_connect_token(cw, tok_a.data(), static_cast<std::uint32_t>(tok_a.size())) == 1, "net_connect_token to server A");
        check(client->link() != nullptr && client->link()->local_address().kind == net::Address::Kind::Local,
              "net_connect_token to same-process server uses in-process link");

        std::int64_t t = 0;
        for (int i = 0; i < 16 && !in_game(*client); ++i) api.net_update(t += kTick);
        check(in_game(*client), "net_connect_token reaches in-game within stepped frames with no real time");
        check(!client->beyond_process() && !sa->beyond_process(), "ABI in-process token connect stays on stepped clock");

        check(api.net_switch_server(cw, tok_b.data(), static_cast<std::uint32_t>(tok_b.size())) == 1, "net_switch_server to server B");
        check(client->link() != nullptr && client->link()->local_address().kind == net::Address::Kind::Local,
              "net_switch_server to same-process server uses in-process link");
        auto stand_ins = [&] {
            ecs::Query q(client->world(), ecs::QueryDesc{{ecs::type_id<NetStandIn>()}, {}, {}, {}, false});
            return q.entity_count();
        };
        for (int i = 0; i < 16 && (stand_ins() != 0 || sb->transport_server()->client_count() == 0); ++i) api.net_update(t += kTick);
        check(in_game(*client) && stand_ins() == 0, "net_switch_server completes within stepped frames with no real time");
        check(sa->transport_server()->client_count() == 0 && sb->transport_server()->client_count() == 1,
              "ABI switch moves client from server A to server B immediately");
        check(!client->beyond_process() && !sb->beyond_process(), "ABI switched in-process pair stays on stepped clock");

        api.net_world_destroy(c_sim);
        api.net_world_destroy(sb_sim);
        api.net_world_destroy(sa_sim);
    }
}
