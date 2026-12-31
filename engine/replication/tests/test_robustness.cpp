#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/physical_animation.hpp"
#include "jage/net/link.hpp"
#include "jage/net/token.hpp"
#include "jage/net/transport.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

struct ReplShot {
    std::uint32_t n = 0;
};
JAGE_SCHEMA_TRAITS(ReplShot);
JAGE_COMPONENT_IMPL(ReplShot, 1) {
    b.internal();
    JAGE_FIELD(n).replicated();
}

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;

void run(LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += kFrame;
        host.update(now);
    }
}

NetTick server_tick(ecs::World& w) {
    NetTick t{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = v.get_read<NetTime>()[0].server_tick; });
    return t;
}

std::uint32_t count_shots(ecs::World& w, bool predicted_only) {
    std::uint32_t n = 0;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<ReplShot>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (!predicted_only || w.has<NetPredictedSpawn>(v.entities()[i])) ++n;
    });
    return n;
}

// The shots of the predicted-spawn test: the client predicts one at tick `wrong` the server never makes, and one at `right` it does.
struct Shots {
    Session* session = nullptr;
    std::uint32_t wrong = 0, right = 0;
};

void shoot(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<Shots*>(user);
    const NetTick t = server_tick(w);
    const std::uint64_t type = core::fnv1a64("repl.shot");
    if (ServerReplication* server = s.session->server()) {
        if (t.value == s.right)
            for (const ecs::Entity c : server->connections()) (void)server->spawn(type, w.get_read<NetConnectionId>(c)->value);
        return;
    }
    const NetTime* time = nullptr;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) time = &v.get_read<NetTime>()[0]; });
    // the wrong shot only on the first pass: a replay of that tick no longer fires it, as after a server correction
    if (time != nullptr && ((t.value == s.wrong && time->resimulating == 0) || t.value == s.right)) (void)s.session->client()->spawn_predicted(type);
}

void install_shots(Session& session, std::uint32_t wrong, std::uint32_t right) {
    auto s = std::make_shared<Shots>();
    s->session = &session;
    s->wrong = wrong;
    s->right = right;
    GhostConfig shot;
    shot.name = "repl.shot";
    shot.mode = NetGhostMode::OwnerPredicted;
    const ecs::Entity prefab = session.world().create<scene::Transform, ReplShot>();
    if (session.server() != nullptr) (void)session.server()->register_prefab(prefab, shot);
    else (void)session.client()->register_prefab(prefab, shot);
    sim::System sys;
    sys.name = "repl-test.shoot";
    sys.subsystem = "net";
    sys.group = session.server() != nullptr ? sim::Group::Simulation : sim::Group::Predicted;
    sys.main = &shoot;
    sys.user = s.get();
    (void)session.simulation().add(std::move(sys));
    session.attach(std::move(s));
}

}  // namespace

// An owned ghost the byte budget leaves out of most snapshots is compared at its own newest tick: no correction on every snapshot.
JAGE_TEST(starved, a_budget_starved_owned_ghost_does_not_correct_on_every_snapshot) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 40;
    rules.push_every = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.server.snapshot_bytes = 42;
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    run(host, now, 0.5);
    // the NPCs outweigh the ship, so the budget leaves the ship out of most snapshots
    ecs::World& sw = host.server().world();
    std::vector<ecs::Entity> npcs;
    ecs::Query q(sw, ecs::QueryDesc{{ecs::type_id<SeaNpc>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { for (const ecs::Entity e : v.entities()) npcs.push_back(e); });
    for (const ecs::Entity e : npcs) {
        (void)sw.add(e, ecs::type_id<NetImportance>());
        sw.get<NetImportance>(e)->value = 40;
    }
    run(host, now, 12);
    const ClientStats& s = host.client(0).client()->stats();
    std::printf("  %llu snapshots, %llu predictions checked, %llu corrections\n", static_cast<unsigned long long>(s.snapshots),
                static_cast<unsigned long long>(s.predictions_checked), static_cast<unsigned long long>(s.corrections));
    check(s.snapshots > 300 && s.predictions_checked > 10 && s.predictions_checked * 2 < s.snapshots, "the ship arrives in under half of the snapshots");
    check(s.corrections <= 2, "no server push, so nothing to correct beyond the first states");
}

// A host write between two steps carries the version of the last capture and still reaches every client.
JAGE_TEST(between_steps, a_write_between_steps_reaches_clients) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, SeaRules{}); };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    const ecs::Entity marker = sw.create<scene::Transform, NetGhost>();
    run(host, now, 2);
    sw.get<scene::Transform>(marker)->position = schema::Vec3{7, 8, 9};
    run(host, now, 1);
    const std::int32_t id = sw.get_read<NetGhost>(marker)->id;
    const ecs::Entity ce = host.client(0).client()->ghost_entity(id);
    const scene::Transform* t = host.client(0).world().get_read<scene::Transform>(ce);
    check(id != 0 && t != nullptr, "the marker is a ghost on the client");
    check(t != nullptr && t->position.x == 7 && t->position.y == 8 && t->position.z == 9, "the write between steps arrived");
}

// Acknowledgements lost for longer than the 32-tick window: the other ghosts keep arriving, none freezes until a keyframe.
JAGE_TEST(ack_loss, an_ack_loss_burst_longer_than_32_ticks_does_not_freeze_other_ghosts) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 12;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    run(host, now, 4);
    ecs::Entity npc{};
    ecs::Query q(host.server().world(), ecs::QueryDesc{{ecs::type_id<SeaNpc>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) npc = v.entities()[0]; });
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity ce = client.ghost_entity(host.server().world().get_read<NetGhost>(npc)->id);
    net::SimProfile lan, lost;
    (void)net::sim_profile("lan", lan);
    lost = lan;
    lost.loss = 1;
    (void)host.set_profile(0, lost, lan);  // up: every acknowledgement lost; down: snapshots arrive
    NetTick last = client.ghost_info(ce).newest_tick;
    std::uint64_t seen = client.stats().snapshots, arrived = 0;
    std::int64_t still = 0, longest = 0;
    for (int f = 0; f < 60 * 3; ++f) {
        if (f == 60 * 2) (void)host.set_profile(0, lan, lan);  // two seconds, 60 ticks without an acknowledgement
        now += kFrame;
        host.update(now);
        // snapshots that arrive while the NPC stays where it was: the NPC is frozen
        const std::uint64_t got = client.stats().snapshots - seen;
        seen = client.stats().snapshots;
        if (f < 60 * 2) arrived += got;
        const NetTick t = client.ghost_info(ce).newest_tick;
        if (got != 0) still = t == last ? still + static_cast<std::int64_t>(got) : 0;
        longest = std::max(longest, still);
        last = t;
    }
    std::printf("  %llu snapshots in the burst, the NPC missing from at most %lld in a row, %llu stale, %llu malformed\n", static_cast<unsigned long long>(arrived),
                static_cast<long long>(longest), static_cast<unsigned long long>(client.stats().stale), static_cast<unsigned long long>(client.stats().malformed));
    check(arrived > 32, "more snapshots arrive in the burst than the acknowledgement window covers");
    check(client.stats().malformed == 0, "no snapshot is dropped whole");
    check(longest < 3, "every snapshot that arrives moves the NPC on");
}

// Upstream ack loss fills the congestion window; when acks return on a non-send frame, no empty queued snapshots arrive.
JAGE_TEST(ack_loss, a_congestion_blocked_server_queues_no_empty_snapshots_on_recovery) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 12;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    run(host, now, 4);
    ecs::Entity npc{};
    ecs::Query q(host.server().world(), ecs::QueryDesc{{ecs::type_id<SeaNpc>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) npc = v.entities()[0]; });
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity ce = client.ghost_entity(host.server().world().get_read<NetGhost>(npc)->id);
    net::SimProfile lan, lost, shifted;
    (void)net::sim_profile("lan", lan);
    lost = lan;
    lost.loss = 1;
    shifted = lan;
    shifted.latency_ms = 18;
    (void)host.set_profile(0, lost, lan);
    NetTick last = client.ghost_info(ce).newest_tick;
    std::uint64_t seen = client.stats().snapshots, arrived = 0;
    std::int64_t still = 0, longest = 0;
    for (int f = 0; f < 60 * 3; ++f) {
        if (f == 60 * 2) (void)host.set_profile(0, shifted, shifted);
        now += kFrame;
        host.update(now);
        const std::uint64_t got = client.stats().snapshots - seen;
        seen = client.stats().snapshots;
        if (f < 60 * 2) arrived += got;
        const NetTick t = client.ghost_info(ce).newest_tick;
        if (got != 0) still = t == last ? still + static_cast<std::int64_t>(got) : 0;
        longest = std::max(longest, still);
        last = t;
    }
    const std::uint64_t dropped = host.server().server()->transport().connection_stats(0).messages_dropped;
    std::printf("  %llu snapshots in the burst, the NPC missing from at most %lld in a row, %llu dropped in send queue\n",
                static_cast<unsigned long long>(arrived), static_cast<long long>(longest), static_cast<unsigned long long>(dropped));
    check(arrived > 32, "more snapshots arrive in the burst than the acknowledgement window covers");
    check(client.stats().malformed == 0 && client.stats().stale == 0, "no snapshot is dropped or stale");
    check(longest == 0, "no empty snapshot arrives when acknowledgements return on a non-send frame");
    check(dropped == 0, "no snapshot expires in the send queue while congestion blocks sending");
}

// A projectile the client predicts and the server never spawns is gone once its tick is confirmed; one the server spawns is adopted.
JAGE_TEST(predicted_spawn, a_mispredicted_projectile_is_gone_after_the_correction) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 30;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "d21";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) {
        install_sea(s, rules);
        install_shots(s, 150, 200);
    };
    LocalHost host(o);
    ecs::World& cw = host.client(0).world();
    bool seen = false;
    while (server_tick(host.server().world()).value < 150) {
        now += kFrame;
        host.update(now);
        seen = seen || count_shots(cw, true) > 0;
    }
    check(seen, "the client predicted the wrong shot ahead of the server");
    run(host, now, 5);
    check(count_shots(cw, true) == 0, "no predicted spawn is left: the wrong one is gone, the right one adopted");
    check(count_shots(cw, false) == 1 && count_shots(host.server().world(), false) == 1, "the client holds the server's one shot, no duplicate");
}

namespace {
// a link with nothing behind it
class IdleLink final : public net::Link {
public:
    bool send(const net::Address&, std::span<const std::uint8_t>) override { return false; }
    std::ptrdiff_t receive(net::Address&, std::span<std::uint8_t>) override { return 0; }
    [[nodiscard]] net::Address local_address() const override { return {}; }
};
}  // namespace

// Bug: ~ServerReplication and ~ClientReplication asked their world for its id, so one destroyed after its world read freed memory.
JAGE_TEST(lifetime_server, a_server_replication_destroyed_after_its_world_unbinds_by_the_id_it_kept) {
    net::Server transport{net::ServerConfig{}};
    auto* world = new ecs::World;
    sim::Simulation simulation(*world);
    ServerReplication server(*world, simulation, transport);
    check(server_of(*world) == &server, "the world is bound to its server");
    delete world;
}

JAGE_TEST(lifetime_client, a_client_replication_destroyed_after_its_world_unbinds_by_the_id_it_kept) {
    IdleLink link;
    net::Client transport(link);
    auto* world = new ecs::World;
    sim::Simulation simulation(*world);
    ClientReplication client(*world, simulation, transport);
    check(client_of(*world) == &client, "the world is bound to its client");
    delete world;
}

// Acceptance: navigation's agents do not move a ghost in a client world; the server's world and the client's own entities they do.
JAGE_TEST(authority, navigation_skips_a_ghost_in_a_client_world) {
    IdleLink link;
    net::Client transport(link);
    ecs::World world, server;
    sim::Simulation simulation(world);
    const ecs::Entity ghost = world.create(), own = world.create(), served = server.create();
    check(world.set(ghost, NetGhost{}) && server.set(served, NetGhost{}), "the ghosts are made");
    check(navigation::has_authority(world, ghost), "a world without a client simulates its ghost");
    {
        const ClientReplication client(world, simulation, transport);
        check(!physics::has_ragdoll_authority(world, ghost) && physics::has_ragdoll_authority(world, own)
              && physics::has_ragdoll_authority(server, served), "only a client ghost consumes the replicated rise");
        check(!navigation::has_authority(world, ghost) && navigation::has_authority(world, own), "the client's world leaves the ghost to the server");
        check(!navigation::set_destination(world, ghost, {1, 0, 1}) && !world.has<navigation::NavAgent>(ghost), "a destination for the ghost is refused");
        check(navigation::has_authority(server, served), "the server's world simulates it");
    }
    check(navigation::has_authority(world, ghost), "the client gone, the ghost is the world's");
}

namespace {

struct ReplicationWarnings {
    std::vector<std::string> lines;
    static void sink(const core::Diagnostic& d, void* user) {
        if (d.severity == core::Severity::Warning && d.subsystem == "replication") static_cast<ReplicationWarnings*>(user)->lines.emplace_back(d.message);
    }
};

// Connects `transport` with a token of a 1 s timeout naming `server` and steps until it gives up: the replication Warnings of the run.
std::vector<std::string> failed_connect_lines(net::Client& transport, const net::Address& server) {
    ecs::World world;
    sim::Simulation simulation(world);
    std::int64_t now = 0;
    ClientReplication client(world, simulation, transport, {}, [&] { return now; });
    net::Key key{};
    key.fill(7);
    net::TokenRequest request;
    request.client_id = 5;
    request.now_unix = 1;
    request.expire_seconds = 3600;
    request.timeout_seconds = 1;
    request.servers = std::span<const net::Address>(&server, 1);
    std::array<std::uint8_t, net::kConnectTokenBytes> token{};
    if (!net::issue_connect_token(key, request, token)) return {"no token issued"};
    ReplicationWarnings seen;
    core::set_diagnostic_sink(&ReplicationWarnings::sink, &seen);
    const bool connecting = transport.connect(token, now);
    for (int i = 0; i < 1200 && connecting && transport.state() != net::ClientState::Disconnected; ++i) {
        now += 50'000'000;
        (void)simulation.step_once();
    }
    (void)simulation.step_once();
    jage::test::install_sink();
    if (!connecting || transport.state() != net::ClientState::Disconnected) seen.lines.emplace_back("the transport did not give up");
    return seen.lines;
}

bool has(const std::string& line, std::string_view part) { return line.find(part) != std::string::npos; }

}  // namespace

// A loopback client whose token names an address no link of its hub has names the unreachable server, not a silent one.
JAGE_TEST(disconnect, a_client_whose_server_is_unreachable_names_it) {
    net::LoopbackHub hub;
    net::LoopbackLink link(hub, 1);
    net::Client transport(link);
    const std::vector<std::string> lines = failed_connect_lines(transport, net::Address::local(2));
    for (const std::string& l : lines) std::printf("%s\n", l.c_str());
    check(lines.size() == 1, "one Warning");
    check(!lines.empty() && lines[0].starts_with("the server local:2 is unreachable: no loopback link has the address local:2"), "the line names the unreachable server and why");
    check(!lines.empty() && !has(lines[0], "no server of the connect token answered"), "no silent server");
}

// A server link that never answers gets the requests: the no-server line says they left this machine and names no local failure.
JAGE_TEST(disconnect, a_silent_servers_line_says_the_requests_left_this_machine) {
    net::LoopbackHub hub;
    net::LoopbackLink link(hub, 1);
    net::LoopbackLink silent(hub, 2);
    net::Client transport(link);
    const std::vector<std::string> lines = failed_connect_lines(transport, silent.local_address());
    for (const std::string& l : lines) std::printf("%s\n", l.c_str());
    check(lines.size() == 1, "one Warning");
    check(!lines.empty() && lines[0].starts_with("no server of the connect token answered: "), "the silent server's line");
    check(!lines.empty() && has(lines[0], " handshake datagrams of this client left this machine for local:2"), "it says the requests left this machine");
    check(!lines.empty() && !has(lines[0], "failed on this machine"), "and names no local failure");
}

namespace {
class RefusingLink final : public net::Link {
public:
    explicit RefusingLink(platform::SendFailure failure) : failure_(std::move(failure)) {}
    bool send(const net::Address&, std::span<const std::uint8_t>) override { ++failure_.count; return false; }
    std::ptrdiff_t receive(net::Address&, std::span<std::uint8_t>) override { return 0; }
    [[nodiscard]] net::Address local_address() const override { return {}; }
    [[nodiscard]] platform::SendFailure send_failure() const override { return failure_; }
private:
    platform::SendFailure failure_;
};
}  // namespace

// A client none of whose requests left this machine names the local failure, whichever kind, and never a server that did not answer.
JAGE_TEST(disconnect, a_client_whose_requests_never_left_names_the_local_failure_not_the_server) {
    struct Case { platform::SendFailureKind kind; int code; const char* text; };
    const Case cases[] = {{platform::SendFailureKind::NoRoute, 65, "No route to host (error 65)"},
                          {platform::SendFailureKind::NetworkDown, 50, "Network is down (error 50)"},
                          {platform::SendFailureKind::Permission, 1, "Operation not permitted (error 1)"},
                          {platform::SendFailureKind::BufferFull, 55, "No buffer space available (error 55)"}};
    net::Address server;
    check(net::parse_address("10.0.1.40:47900", server), "the server's address");
    for (const Case& c : cases) {
        platform::SendFailure failure;
        failure.kind = c.kind;
        failure.code = c.code;
        failure.text = c.text;
        RefusingLink link(failure);
        net::Client transport(link);
        const std::vector<std::string> lines = failed_connect_lines(transport, server);
        for (const std::string& l : lines) std::printf("%s\n", l.c_str());
        const net::ConnectAttempt& attempt = transport.connect_attempt();
        const std::string kind = "(" + std::string(platform::send_failure_kind_name(c.kind)) + ")";
        check(attempt.sent == 0 && attempt.failed > 0 && attempt.failure.kind == c.kind && attempt.cause() == net::ConnectAttempt::Cause::LocalSend, "nothing left, every send failed here");
        check(lines.size() == 1, "one Warning");
        check(!lines.empty() && lines[0].starts_with("no connection request of this client left this machine: its ") && has(lines[0], " sends to 10.0.1.40:47900 failed here"), "the line names the local failure");
        check(!lines.empty() && has(lines[0], std::string(c.text) + " " + kind) && has(lines[0], "; the token and the server were never reached"), "with the system's text and its kind");
        check(!lines.empty() && !has(lines[0], "no server of the connect token answered"), "and blames no server");
    }
}

// A client whose clock runs a millionth of real time steps hours apart while its server keeps sending: the messages it takes from
// the transport and holds for its next step stay within max_held_bytes, the rest waits in the transport under its own bound.
JAGE_TEST(between_steps, a_client_that_hardly_steps_holds_at_most_its_bound) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 12;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.client.max_held_bytes = 16 * 1024;
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    run(host, now, 2);
    check(host.client(0).simulation().set_time_scale(0.000001), "the client's clock slows to a millionth");
    run(host, now, 20);
    const ClientStats& st = host.client(0).client()->stats();
    std::printf("  held at most %llu bytes, %llu now, snapshots %llu\n", static_cast<unsigned long long>(st.held_bytes_max), static_cast<unsigned long long>(st.held_bytes),
                static_cast<unsigned long long>(st.snapshots));
    check(st.held_bytes_max >= 16 * 1024 && st.held_bytes_max < 16 * 1024 + 2048, "it holds its bound and one message beyond, not what 20 s of snapshots bring");
}

namespace {

enum class LoadingAt { Request, Accepted, Welcome };

bool loading_join(bool web, LoadingAt point, int seconds) {
    std::int64_t now = 0;
    SessionOptions so;
    so.max_clients = 2;
    so.clock = [&] { return now; };
    if (web) {
        so.web.websocket = std::uint16_t{0};
        so.web.options.hosts = {"127.0.0.1"};
        so.web.options.origins = {"*"};
    }
    Session server(so);
    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = so.clock;
    Session client(co);
    SeaRules rules;
    rules.npcs = 0;
    rules.push_every = 0;
    install_sea(server, rules);
    install_sea(client, rules);
    std::string error;
    if (!server.listen(net::Address::ipv4(127, 0, 0, 1, 0), error)) return false;
    const net::Address at = server.listen_address();
    const auto token = local_token(1, std::span(&at, 1));
    if (web) {
        if (server.web_endpoints().empty() || !client.connect_web(server.web_endpoints().front(), token, error)) return false;
    } else if (!client.connect_udp(token, error)) return false;
    net::Client& guest = *client.transport_client();
    net::Server& host = *server.transport_server();
    if (!client.link()->any_thread()) return false;
    const auto end = platform::monotonic_ns() + test::kNetworkBudgetNs;
    const auto until = [&](auto ready, auto pump) {
        while (!ready()) {
            if (guest.state() == net::ClientState::Disconnected || platform::monotonic_ns() >= end) return false;
            pump();
            if (!ready()) platform::sleep_ns(1'000'000);
        }
        return true;
    };
    // Only the web upgrade needs real time. Stop the owner at the selected packet boundary.
    const auto opening = platform::monotonic_ns();
    if (!until([&] { return guest.connect_attempt().sent != 0; }, [&] {
            now = platform::monotonic_ns() - opening;
            client.update_transport(now);
        })) return false;
    if (point != LoadingAt::Request) {
        if (!until([&] { return host.client_count() == 1; }, [&] {
                client.update_transport(now);
                server.update_transport(now);
            })) return false;
        if (guest.state() != net::ClientState::SendingResponse) return false;
        if (point == LoadingAt::Welcome) {
            server.update(now);
            server.update(now += 40'000'000);
            if (!until([&] { return guest.connection_stats().messages_delivered != 0; }, [&] { guest.update(now); })) return false;
        }
    }
    const auto stood = now;
    const auto advance = [&] {
        guest.keep_alive(now);
        server.update(now);
    };
    // Give the socket threads time to deliver each second's traffic before the next virtual second.
    for (int i = 0; i < seconds; ++i) {
        const auto received = host.stats().packets_received;
        const auto heard = guest.connection_stats().packets_received;
        now += i == 0 ? 300'000'000 : 100'000'000;
        advance();
        if (guest.connection_stats().messages_sent != 1) return false;
        if (!until([&] { return host.stats().packets_received > received && guest.connection_stats().packets_received > heard; }, advance)) return false;
        const auto next = stood + std::int64_t{i + 1} * 1'000'000'000;
        while (now < next) {
            now += 100'000'000;
            advance();
        }
    }
    const auto connections = server.server()->connections();
    if (connections.size() != 1 || !server.server()->version_matched(connections.front()) || guest.connection_stats().messages_sent != 1) return false;
    if (now - stood != std::int64_t{seconds} * 1'000'000'000 || client.steps() != 0) return false;
    if (!until([&] { return server.server()->stats().in_game == 1 && client.client()->stats().snapshots != 0; }, [&] {
            now += kFrame;
            client.update(now);
            server.update(now);
        })) return false;
    return host.stats().connects == 1 && guest.state() == net::ClientState::Connected;
}

}  // namespace

JAGE_TEST(web, a_loading_client_joins_on_the_first_attempt_over_udp_and_websocket) {
    for (const bool web : {false, true}) {
        for (const int seconds : {8, 30}) {
            const std::string label = std::string(web ? "WebSocket " : "UDP ") + std::to_string(seconds) + " s after ";
            check(loading_join(web, LoadingAt::Request, seconds), label + "the request");
            check(loading_join(web, LoadingAt::Accepted, seconds), label + "acceptance");
            check(loading_join(web, LoadingAt::Welcome, seconds), label + "the welcome");
        }
    }
}
