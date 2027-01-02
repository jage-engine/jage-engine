#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/build/publish.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/net/token.hpp"
#include "jage/persist/client_content.hpp"
#include "jage/persist/harbour.hpp"
#include "jage/persist/hosting.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/server_exit.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/authority.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/streamed_world.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "streamed_world.hpp"

using namespace jage::persist;
using namespace jage::persist::test_detail;
namespace core = jage::core;
namespace ecs = jage::ecs;
namespace net = jage::net;
namespace platform = jage::platform;
namespace replication = jage::replication;
namespace scene = jage::scene;
using jage::test::check;

namespace {

// Every persist line of the log while it lives, passed on to the sink before it.
struct Log {
    std::vector<std::string> lines;
    core::DiagnosticSink before = nullptr;
    void* user = nullptr;
    Log() {
        before = core::diagnostic_sink(&user);
        core::set_diagnostic_sink([](const core::Diagnostic& d, void* self) {
            auto& l = *static_cast<Log*>(self);
            if (d.subsystem == "persist") l.lines.emplace_back(d.message);
            if (l.before != nullptr) l.before(d, l.user);
        }, this);
    }
    ~Log() { core::set_diagnostic_sink(before, user); }
    [[nodiscard]] int count(std::string_view part) const {
        int n = 0;
        for (const std::string& s : lines) n += s.find(part) != std::string::npos ? 1 : 0;
        return n;
    }
};

struct OpenRig {
    std::unique_ptr<replication::Session> server;
    explicit OpenRig(std::uint32_t places = replication::SessionOptions{}.max_clients) {
        replication::SessionOptions so;
        so.max_clients = places;
        so.role = replication::NetRole::Server;
        so.name = "coop";
        server = std::make_unique<replication::Session>(so);
        std::string error;
        check(server->listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "the server listens: " + error);
    }
    ecs::World& world() { return server->world(); }
    bool host(std::string_view text, std::string& error) {
        Value v;
        core::json::ParseError pe;
        check(core::json::parse(text, v, pe), "the settings parse");
        return attach_hosted(*server, v, error);
    }
    void join(replication::Session& client, replication::NetTicket ticket, std::uint32_t timeout_seconds = net::kSilenceSeconds) {
        install_harbour(client);
        std::array<std::uint8_t, net::kConnectTokenBytes> token{};
        const net::Address at = server->listen_address();
        net::TokenRequest req;
        req.client_id = net::random_u64() >> 1;
        req.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
        req.servers = std::span<const net::Address>(&at, 1);
        req.key_id = replication::kLocalKeyId;
        req.timeout_seconds = timeout_seconds;
        replication::write_ticket(ticket, req.user_data);
        std::string error;
        check(net::issue_connect_token(replication::local_token_key(), req, token) && client.connect_udp(token, error), "the client connects: " + error);
    }
    bool run(std::initializer_list<replication::Session*> clients, const std::function<bool()>& done) {
        for (const jage::test::HangDeadline wait; !done() && wait.open(); platform::sleep_ns(2'000'000)) {
            server->update();
            for (replication::Session* c : clients) c->update();
        }
        return done();
    }
    ecs::Entity ship(replication::Session& c) { return c.client() != nullptr && c.client()->connection_id() > 0 ? harbour_ship(*server, c.client()->connection_id()) : ecs::Entity{}; }
};

replication::SessionOptions client_options() {
    replication::SessionOptions o;
    o.role = replication::NetRole::Client;
    return o;
}

std::string streamed_text(const ecs::World& w) {
    const jage::streaming::StreamedWorld at = jage::streaming::streamed_world_of(w);
    return at.name.empty() ? std::string() : at.name + " " + at.folder + (at.ground ? ", its ground in" : "");
}

OpenServerConfig streamed_open(const std::string& project, const std::string& cache, std::shared_ptr<KvStore> save) {
    OpenServerConfig c;
    c.name = "coop";
    c.server.project = project;
    c.world.world = "world";
    c.world.cache = cache;
    c.world.spawn = jage::schema::Vec3{224, 0, 224};
    c.world.source.activate_radius = 0;
    c.world.source.load_radius = 1;
    c.world.source.linger_s = 0;
    c.save = std::move(save);
    return c;
}

std::shared_ptr<KvStore> store_at(const std::string& folder) {
    auto s = std::make_shared<KvStore>();
    std::string error;
    check(s->open(folder, error), "the store opens: " + error);
    return s;
}

// The open server of a streamed world with the chunks at (32, 32) and (160, 32) activated.
struct SavedWorld {
    OpenRig rig;
    HostedServer* hosted = nullptr;
    std::shared_ptr<KvStore> save;
    std::atomic<std::uint64_t> stored{0};  // the last capture a commit stored
    SavedWorld(const std::string& root, const std::string& project) : save(store_at(platform::join(root, "save"))) {
        std::string error;
        hosted = attach_open_server(*rig.server, streamed_open(project, platform::join(root, "cache"), save), error);
        check(hosted != nullptr, "the server hosts the streamed world: " + error);
        if (hosted == nullptr) return;
        for (const float x : {32.0f, 160.0f}) {
            const ecs::Entity e = world().create<scene::Transform, scene::LocalToWorld, jage::streaming::StreamingSource>();
            world().get<scene::Transform>(e)->position = jage::schema::Vec3{x, 0, 32};
            *world().get<jage::streaming::StreamingSource>(e) = jage::streaming::StreamingSource{0, 1, 0, jage::streaming::SourceTarget::Activated, 0};
        }
        check(rig.run({}, [&] { return residency().activated(cell(32)) && residency().activated(cell(160)); }), "both chunks activate");
    }
    ecs::World& world() { return rig.world(); }
    jage::streaming::Residency& residency() { return *hosted->world().residency(); }
    std::uint32_t cell(double x) { return hosted->world().index()->cell_of(x, 32); }
    void steps(int n) {
        for (int i = 0; i < n; ++i) (void)rig.run({}, [&, at = rig.server->simulation().clock().step] { return rig.server->simulation().clock().step > at; });
    }
    std::uint64_t capture(KvBatch& batch) {
        std::string why;
        const std::uint64_t n = hosted->owner().capture_streamed(batch, stored, why);
        check(n != 0, "the world is captured: " + why);
        return n;
    }
    // What a game does with a batch, on any thread.
    bool commit(const KvBatch& batch, std::uint64_t capture) {
        std::string error;
        if (!save->commit(batch, error)) return false;
        stored = capture;
        return true;
    }
    ecs::Entity crate(float x) {
        const ecs::Entity e = world().create<scene::Transform, HarbourCrate, ZoneChunkObject>();
        world().get<scene::Transform>(e)->position = jage::schema::Vec3{x, 0, 32};
        world().get<HarbourCrate>(e)->goods[0] = 3;
        return e;
    }
};

// A game that knows where a character stood and spawns its body there once the ground is loaded.
struct Game {
    HostedServer* hosted;
    ecs::Query requests;
    jage::schema::Vec3 position{32, 0, 32};
    ecs::Entity body{};
    int waited = 0;
    bool loaded = false;
    Game(OpenRig& r, HostedServer& server)
        : hosted(&server), requests(r.world(), ecs::QueryDesc{{ecs::type_id<replication::NetAdmission>(), ecs::type_id<replication::NetEventSource>()}, {}, {}, {}, false}) {
        jage::sim::System s;
        s.name = "test.open.admission";
        s.subsystem = "persist";
        s.group = jage::sim::Group::Input;
        s.order = 0;
        s.user = this;
        s.main = [](ecs::World& world, const jage::sim::Tick&, void* user) { static_cast<Game*>(user)->admit(world); };
        std::string error;
        check(r.server->simulation().add(std::move(s), &error) != jage::sim::kNoSystem, error);
    }
    void admit(ecs::World& world) {
        std::vector<std::pair<ecs::Entity, ecs::Entity>> asked;
        requests.each_chunk([&](ecs::ChunkView& v) {
            for (std::uint32_t i = 0; i < v.count; ++i) asked.emplace_back(v.entities()[i], ecs::Entity::from_id(v.get_read<replication::NetEventSource>()[i].connection.id));
        });
        for (const auto& [request, connection] : asked) {
            std::string why;
            const HostedServer::Ground at = hosted->hold_admission(connection, position, why);
            if (at == HostedServer::Ground::Waiting) ++waited;
            if (at != HostedServer::Ground::Ready) continue;
            loaded = hosted->world().residency()->activated(hosted->world().chunk_at(jage::scene::to_world(world, position)));
            world.destroy(request);
            world.add(connection, ecs::type_id<replication::NetApproved>());
            world.add(connection, ecs::type_id<replication::NetInGame>());
            body = world.create<scene::Transform, replication::NetActor, replication::NetOwner>();
            world.get<scene::Transform>(body)->position = position;
            world.get<replication::NetActor>(body)->kind = replication::NetActorKind::Player;
            world.get<replication::NetOwner>(body)->connection = world.get_read<replication::NetConnectionId>(connection)->value;
            world.get<replication::NetCommandTarget>(connection)->target = jage::schema::EntityRef{body.id()};
        }
    }
};

}  // namespace

JAGE_TEST(hosted, a_body_of_the_open_server_lingers_is_taken_back_and_leaves) {
    Log log;
    OpenRig r;
    install_harbour(*r.server);
    std::string error;
    check(r.host(R"({"name": "coop", "linger": 600, "kill_y": -50, "spawn": [0, 2, 0]})", error), "the open server attaches: " + error);
    HostedServer* hosted = HostedServer::of(r.world());
    if (hosted == nullptr) return;
    check(r.run({}, [&] { return log.count("entities carry ZoneRecord, and nothing here stores world records") == 1; }), "an entity with ZoneRecord gives a warning");
    ecs::World& w = r.world();
    replication::Session first(client_options()), second(client_options());
    r.join(first, {3, 9, 0});
    check(r.run({&first}, [&] { return w.has<PersistentActor>(r.ship(first)); }), "the game's body becomes its character's");
    const ecs::Entity body = r.ship(first);
    if (!w.alive(body)) return;
    check(w.get_read<PersistentActor>(body)->character == 9 && hosted->players() == 1, "character 9 plays");
    w.get<scene::Transform>(body)->position.y = -100;
    check(r.run({&first}, [&] { return w.get_read<scene::Transform>(body)->position.y == 2.0f; }), "a body below the kill height stands at the spawn again");
    first.disconnect();
    check(r.run({&first}, [&] { return w.has<ZoneLinger>(body); }) && hosted->lingering() == 1, "the body waits for its character");
    r.join(second, {3, 9, 0});
    check(r.run({&second}, [&] { return w.alive(body) && !w.has<ZoneLinger>(body) && r.ship(second) == body; }), "the next login takes the same body back");
    w.add(body, ecs::type_id<ZoneLeaveAtOnce>());
    second.disconnect();
    check(r.run({&second}, [&] { return !w.alive(body); }) && hosted->bodies().empty(), "a body told to leave at once does");
    check(log.count("carry ZoneRecord") == 1, "the warning comes once");
}

// A player whose client fell silent comes back to a full server: the older connection is closed with its reason, and the new one has the body.
JAGE_TEST(hosted, a_player_comes_back_to_a_full_open_server) {
    OpenRig r(1);
    install_harbour(*r.server);
    std::string error;
    check(r.host(R"({"name": "coop", "linger": 600, "spawn": [0, 2, 0]})", error), "the open server attaches: " + error);
    if (HostedServer::of(r.world()) == nullptr) return;
    ecs::World& w = r.world();
    replication::Session lost(client_options()), other(client_options()), back(client_options());
    r.join(lost, {3, 9, 0}, 600);
    check(r.run({&lost}, [&] { return w.has<PersistentActor>(r.ship(lost)); }), "character 9 has the only place");
    const ecs::Entity body = r.ship(lost);
    // from here on its client is silent
    r.join(other, {4, 10, 0});
    check(r.run({&other}, [&] { return other.client()->transport().state() == net::ClientState::Disconnected; }) && other.client()->transport().last_reason() == net::DisconnectReason::Denied, "another player finds the server full");
    r.join(back, {3, 9, 0});
    check(r.run({&back}, [&] { return w.alive(body) && r.ship(back) == body && w.has<PersistentActor>(body) && !w.has<ZoneLinger>(body); }), "the player has the same body again");
    const auto link = [&] { return lost.world().get_read<replication::NetConnection>(lost.client()->connection()); };
    check(r.run({&lost, &back}, [&] { return link() != nullptr && link()->state == replication::NetLinkState::Disconnected && r.server->server()->transport().client_count() == 1; }), "and the older connection is closed");
    check(link() != nullptr && link()->game_code == static_cast<std::uint16_t>(ZoneRefusalCode::LoggedInElsewhere), "its client reads that the player logged in again");
}

JAGE_TEST(hosted, a_player_the_policy_kicks_leaves_no_waiting_body) {
    OpenRig r;
    install_harbour(*r.server);
    std::string error;
    check(r.host(R"({"name": "coop", "linger": 600})", error), "the open server attaches: " + error);
    HostedServer* hosted = HostedServer::of(r.world());
    if (hosted == nullptr) return;
    ecs::World& w = r.world();
    struct Cheat {
        replication::ServerReplication* server;
        ecs::Entity connection{};
    } cheat{r.server->server()};
    jage::sim::System s;
    s.name = "test.open.cheat";
    s.subsystem = "persist";
    s.group = jage::sim::Group::Simulation;
    s.user = &cheat;
    s.main = [](ecs::World&, const jage::sim::Tick&, void* user) {
        Cheat& c = *static_cast<Cheat*>(user);
        if (c.connection.id() == 0) return;
        auto& a = c.server->authority();
        (void)a.report(std::exchange(c.connection, ecs::Entity{}), a.declare("test.cheat", replication::CheckKind::Game), 1, 0, 0, replication::Response::Kick);
    };
    check(r.server->simulation().add(std::move(s), &error) != jage::sim::kNoSystem, error);
    replication::Session client(client_options());
    r.join(client, {3, 9, 0});
    check(r.run({&client}, [&] { return w.has<PersistentActor>(r.ship(client)); }), "character 9 plays");
    const ecs::Entity body = r.ship(client);
    cheat.connection = r.server->server()->connection(client.client()->connection_id());
    check(r.run({&client}, [&] { return !w.alive(body); }), "the kicked player's body leaves at once");
    check(hosted->lingering() == 0 && hosted->bodies().empty(), "nothing waits for the player's next login");
}

JAGE_TEST(hosted, a_world_is_hosted_once) {
    OpenRig r;
    std::string error;
    HostedServer* first = attach_open_server(*r.server, OpenServerConfig{}, error);
    check(first != nullptr && first->label() == "server coop", "the open server attaches: " + error);
    OpenServerConfig other;
    other.name = "second";
    check(attach_open_server(*r.server, std::move(other), error) == nullptr && error == "server second: the world is hosted already, by server coop", error);
    check(HostedServer::of(r.world()) == first, "the first server stays");
}

JAGE_TEST(hosted, a_termination_ends_the_open_server_with_exit_0) {
    const TerminationDrain drain;
    int code = -1;
    clear_exit_request();
    std::string error;
    {
        OpenRig r;
        check(r.host(R"({"name": "coop"})", error), "the open server attaches: " + error);
        platform::request_termination();
        check(!exit_requested(code), "an attached server ends the process itself");
        check(r.run({}, [&] { return exit_requested(code); }) && code == 0, "the server ends with exit 0");
        clear_exit_request();
    }
    OpenRig r;
    check(r.host(R"({"name": "coop", "drain_notice": 600})", error), "a server with a notice attaches: " + error);
    ecs::Query notices(r.world(), ecs::QueryDesc{{ecs::type_id<ZoneDrainNotice>()}, {}, {}, {}, true});
    platform::request_termination();
    check(r.run({}, [&] { return notices.entity_count() == 1; }) && !exit_requested(code), "the game is told and has its time");
    ecs::Entity notice{};
    notices.each_chunk([&](ecs::ChunkView& v) { notice = v.entities()[0]; });
    r.world().destroy(notice);
    check(r.run({}, [&] { return exit_requested(code); }) && code == 0, "a notice the game took away ends the server");
    clear_exit_request();
}

namespace {

// A provider of a module: one setting of its own, and it refuses one of the open server's.
constexpr std::string_view kSeaKeys[] = {"tide"};
bool check_sea(const jage::core::json::Value& settings, std::string& error) {
    if (settings.find("save") != nullptr) error = "sea keeps no store";
    return settings.find("save") == nullptr;
}
bool attach_sea(replication::Session& server, const jage::core::json::Value& settings, std::string& error) {
    OpenServerConfig config;
    config.name = "sea";
    return check_sea(settings, error) && attach_open_server(server, std::move(config), error) != nullptr;
}
JAGE_HOSTING_PROVIDER("sea", kSeaKeys, &attach_sea, &check_sea);

}  // namespace

JAGE_TEST(hosted, a_provider_hosts_under_its_name_with_its_own_setting) {
    OpenRig r;
    std::string error;
    check(r.host(R"({"provider": "sea", "tide": 3})", error) && HostedServer::of(r.world()) != nullptr && HostedServer::of(r.world())->label() == "server sea", "the provider sea hosts the world: " + error);
}

JAGE_TEST(hosted, a_setting_nobody_chosen_knows_refuses_the_server) {
    struct Case {
        const char *settings, *error;
    };
    for (const Case& c : {Case{R"({"colour": "red"})", "no hosting provider knows the setting colour"},
                          Case{R"({"tide": 3})", "the setting tide belongs to the hosting provider sea, and this server names none"},
                          Case{R"({"provider": "nowhere"})", "this build has no hosting provider nowhere"},
                          Case{R"({"provider": "sea", "save": 1})", "sea keeps no store"},
                          Case{R"({"linger": -1})", "linger takes a number from 0 to 3600"},
                          Case{R"({"save": 77})", "save names no open store"},
                          Case{R"({"project": "/nowhere"})", "the server's project"},
                          Case{R"({"world": "world"})", "the world world needs the project it is a document of"}}) {
        OpenRig r;
        std::string error;
        check(!r.host(c.settings, error) && error.find(c.error) != std::string::npos && HostedServer::of(r.world()) == nullptr, std::string(c.settings) + ": " + error);
    }
}

JAGE_TEST(hosted, the_open_server_takes_the_policy_of_its_project) {
    const jage::test::TempDir dir("hosted-policy");
    const std::string folder = platform::join(dir.path(), "game");
    std::string error;
    check(platform::create_directories(folder), "the project's folder");
    for (const auto& [authority, ok] : {std::pair{R"({"thresholds": {"kick": 7}})", true}, std::pair{R"({"thresholds": {"kick": "seven"}})", false}}) {
        check(platform::write_text(platform::join(folder, "project.json"), std::string(R"({"format": "jage-project", "version": 1, "name": "coop", "authority": )") + authority + "}"), "the project is written");
        OpenRig r;
        const bool hosted = r.host(core::json::write(Value(Object{{"project", Value(folder)}})), error);
        check(hosted == ok, std::string(authority) + ": " + error);
        const std::string policy(r.server->server()->authority().policy());
        check(ok ? policy.find('7') != std::string::npos : error.find("invalid authority.thresholds.kick") != std::string::npos, "the project's policy is set, or its fault named: " + policy + error);
    }
}

JAGE_TEST(hosted, a_saved_streamed_world_is_equal_after_a_restart) {
    const jage::test::TempDir dir("hosted-saved");
    const std::string root = dir.path(), project = streamed_project_in(root);
    std::uint64_t door = 0, kept = 0, sunk = 0;
    core::Sha256 before{};
    {
        SavedWorld s(root, project);
        if (s.hosted == nullptr) return;
        ecs::World& w = s.world();
        for (const jage::streaming::StableEntry& e : s.residency().package(s.cell(32))->stable)
            if (door == 0 && e.kind == static_cast<std::uint32_t>(jage::streaming::StableKind::Row)) door = e.stable;
        const ecs::Entity first = s.crate(32), second = s.crate(160);
        s.steps(2);
        const auto id = [&](ecs::Entity e) { const ecs::StableId* i = w.get_read<ecs::StableId>(e); return i != nullptr ? i->value : 0; };
        sunk = id(first);
        kept = id(second);
        check(door != 0 && sunk != 0 && kept != 0, "a chunk object and two marked crates have ids");
        KvBatch one;
        const std::uint64_t n1 = s.capture(one);
        one.put("player/9", "gold 5");
        check(s.commit(one, n1) && s.save->contains("player/9"), "one commit holds the world and the game's own record");

        // the door turns and the first crate sinks: the batch that holds both is refused, the next one dropped
        w.get<scene::Transform>(ecs::find_stable(w, door))->rotation = jage::schema::Quat{0.0f, 0.70710677f, 0.0f, 0.70710677f};
        w.destroy(first);
        s.steps(2);
        KvBatch refused, dropped, last;
        (void)s.capture(refused);
        (void)s.capture(dropped);
        const std::uint64_t n4 = s.capture(last);
        const auto holds = [&](const KvBatch& b, std::uint64_t stable, bool put) {
            char key[64];
            std::snprintf(key, sizeof key, "chunkstate/world/%016llx", static_cast<unsigned long long>(stable));
            for (const KvBatch::Op& op : b.ops()) if (op.key == key && op.put == put) return true;
            return false;
        };
        check(holds(refused, door, true) && holds(refused, sunk, false), "the refused batch holds the door and the crate's erase");
        check(holds(last, door, true) && holds(last, sunk, false), "both are in the next capture again");
        check(s.commit(last, n4), "the last capture is committed");
        KvBatch none;
        (void)s.capture(none);
        check(holds(none, door, true) && !holds(none, sunk, false), "a stored erase is not written again");
        before = stable_state_hash(w);
    }
    SavedWorld s(root, project);
    if (s.hosted == nullptr) return;
    ecs::World& w = s.world();
    check(s.rig.run({}, [&] { return w.alive(ecs::find_stable(w, kept)); }) && !w.alive(ecs::find_stable(w, sunk)), "the second crate is back and the sunk one is not");
    check(w.get_read<scene::Transform>(ecs::find_stable(w, door))->rotation.w == 0.70710677f, "the door is as it was");
    check(stable_state_hash(w) == before, "the world is equal after the restart");
}

JAGE_TEST(hosted, commits_on_another_thread_run_beside_the_next_captures) {
    const jage::test::TempDir dir("hosted-worker");
    const std::string root = dir.path(), project = streamed_project_in(root);
    core::Sha256 before{};
    std::uint64_t kept = 0;
    {
        SavedWorld s(root, project);
        if (s.hosted == nullptr) return;
        ecs::World& w = s.world();
        const ecs::Entity stays = s.crate(160);
        ecs::Entity comes{};
        std::thread writer;
        std::atomic<int> failed{0};
        for (int i = 0; i < 40; ++i) {
            if (w.alive(comes)) w.destroy(comes);
            comes = s.crate(32);
            s.steps(1);
            KvBatch batch;
            const std::uint64_t n = s.capture(batch);
            if (writer.joinable()) writer.join();
            writer = std::thread([&s, &failed, n, b = std::move(batch)] { if (!s.commit(b, n)) ++failed; });
        }
        writer.join();
        check(failed == 0 && s.save->keys("chunkstate/world/").size() == 2, "every commit is stored, and only the two crates that live are");
        kept = w.get_read<ecs::StableId>(stays)->value;
        before = stable_state_hash(w);
    }
    SavedWorld s(root, project);
    if (s.hosted == nullptr) return;
    check(s.rig.run({}, [&] { return s.world().alive(ecs::find_stable(s.world(), kept)); }) && stable_state_hash(s.world()) == before, "the world is equal after the restart");
}

JAGE_TEST(hosted, a_server_without_a_store_or_a_streamed_world_captures_nothing) {
    const jage::test::TempDir dir("hosted-nothing");
    KvBatch batch;
    std::string error, why;
    OpenRig plain;
    HostedServer* a = attach_open_server(*plain.server, OpenServerConfig{}, error);
    check(a != nullptr && a->owner().capture_streamed(batch, 0, why) == 0 && why.find("without a store") != std::string::npos, "no store: " + why);
    Log log;
    OpenRig stored;
    OpenServerConfig c;
    c.save = store_at(platform::join(dir.path(), "save"));
    HostedServer* b = attach_open_server(*stored.server, std::move(c), error);
    check(b != nullptr && b->owner().capture_streamed(batch, 0, why) == 0 && why.find("streams no world") != std::string::npos, "no streamed world: " + why);
    check(log.count("streams no world, so its save store gets no world state") == 1 && batch.size() == 0, "said when the server attaches");
}

// A game's code on the server reads the world it hosts before the first step, and whether the guest spawn's ground is in.
JAGE_TEST(hosted, a_hosted_server_names_its_streamed_world_from_its_first_step) {
    const jage::test::TempDir dir("hosted-named");
    const std::string root = dir.path(), project = streamed_project_in(root);
    OpenRig r;
    check(streamed_text(r.world()).empty(), "a server that hosts no world names none: " + streamed_text(r.world()));
    std::string error;
    HostedServer* hosted = attach_open_server(*r.server, streamed_open(project, platform::join(root, "cache"), nullptr), error);
    if (hosted == nullptr) { check(false, "the server hosts the streamed world: " + error); return; }
    check(streamed_text(r.world()) == "world scenes/world", "before the first step, no chunk in: " + streamed_text(r.world()));
    check(r.run({}, [&] { return !hosted->world().spawn_waits(); }), "the guest spawn's chunk activates");
    check(streamed_text(r.world()) == "world scenes/world, its ground in", "with the guest spawn's chunk: " + streamed_text(r.world()));
    ecs::World other;
    check(streamed_text(other).empty(), "another world of the process names none: " + streamed_text(other));
}

JAGE_TEST(hosted, a_login_waits_for_the_ground_its_game_names) {
    const jage::test::TempDir dir("hosted-ground");
    const std::string root = dir.path(), project = streamed_project_in(root);
    OpenRig r;
    std::string error;
    HostedServer* hosted = attach_open_server(*r.server, streamed_open(project, platform::join(root, "cache"), nullptr), error);
    if (hosted == nullptr) { check(false, "the server hosts the streamed world: " + error); return; }
    ecs::World& w = r.world();
    Game game(r, *hosted);
    check(r.run({}, [&] { return !hosted->world().spawn_waits(); }), "the guest spawn's chunk activates");
    replication::Session client(client_options());
    r.join(client, {3, 9, 0});
    check(r.run({&client}, [&] { return w.alive(game.body) && w.has<PersistentActor>(game.body); }), "the login is admitted and its body is its character's: waited " + std::to_string(game.waited) + ", players " + std::to_string(hosted->players()) + ", body " + std::to_string(game.body.id()));
    check(game.waited == 1 && game.loaded, "its request went once and came back when the chunk was activated");
    std::string why;
    check(hosted->hold_admission(ecs::Entity{}, {32, 0, 32}, why) == HostedServer::Ground::Refused && !why.empty(), "an entity that is no connection: " + why);
}

JAGE_TEST(hosted, a_login_whose_ground_does_not_come_is_refused) {
    const jage::test::TempDir dir("hosted-no-ground");
    const std::string root = dir.path(), project = streamed_project_in(root);
    Log log;
    OpenRig r;
    std::string error;
    OpenServerConfig c = streamed_open(project, platform::join(root, "cache"), nullptr);
    c.world.arrival_wait_seconds = 0;
    HostedServer* hosted = attach_open_server(*r.server, std::move(c), error);
    if (hosted == nullptr) { check(false, "the server hosts the streamed world: " + error); return; }
    Game game(r, *hosted);
    check(r.run({}, [&] { return !hosted->world().spawn_waits(); }), "the guest spawn's chunk activates");
    replication::Session late(client_options()), lost(client_options());
    r.join(late, {3, 9, 0});
    check(r.run({&late}, [&] { return log.count("character 9 was not admitted (content_missing)") == 1; }), "a login whose chunk did not activate in time is refused");
    check(log.count("did not activate within 0 s") == 1 && game.waited == 1, "it waited once and the log names why");
    game.position.x = std::numeric_limits<float>::quiet_NaN();
    r.join(lost, {4, 10, 0});
    check(r.run({&late, &lost}, [&] { return log.count("character 10 was not admitted (record_unreadable): the position its game names is not finite") == 1; }), "a login without a finite position is refused");
    check(hosted->requests().empty() && game.waited == 1 && !r.world().alive(game.body), "no request is left and no body was spawned");
}

JAGE_TEST(hosted, a_patch_of_the_open_server_reaches_its_client) {
    const jage::test::TempDir dir("hosted-patch");
    const std::string root = dir.path(), project = streamed_project_in(root), next = platform::join(root, "next");
    std::string error;
    check(jage::test::copy_project(project, next, error), "the project copies: " + error);
    {
        const std::string chunk = platform::join(next, "scenes/world/chunks/000_000");
        scene::Document doc;
        std::vector<scene::Issue> issues;
        check(doc.load(chunk, issues), "chunk 000_000 opens");
        const scene::Entity* found = doc.find_name("object-3");
        if (found == nullptr) return;
        doc.find(found->id)->components["Transform"].find("position")->as_array()[1] = Value(41.0);
        check(doc.save(chunk, issues), "release 2 moves an object");
    }
    const std::string runtime = fake_runtime(platform::join(root, "runtime"), "test"), one = platform::join(root, "one"), two = platform::join(root, "two"), origin = platform::join(root, "origin");
    if (!server_build(project, runtime, one, 1) || !server_build(next, runtime, two, 2)) return;
    const std::string key = jage::build::SigningKey::development().public_hex();
    jage::build::PublishReport published;
    check(jage::build::publish_origin(two, two, key, origin, published, error), "release 2 is published: " + error);

    OpenRig r;
    install_harbour(*r.server);
    OpenServerConfig c = streamed_open(project, platform::join(root, "cache"), store_at(platform::join(root, "save")));
    const std::shared_ptr<KvStore> save = c.save;
    c.world.content_base = one;
    c.world.origin = origin;
    c.world.trusted_key = key;
    c.world.cache.clear();
    HostedServer* hosted = attach_open_server(*r.server, std::move(c), error);
    if (hosted == nullptr) { check(false, "the server hosts release 1: " + error); return; }
    // the client's half: it takes each release it is told and names it, which opens the release gate
    struct Follower {
        replication::Session session{client_options()};
        std::vector<std::uint64_t> told;
        bool answer = false;
    } client;
    jage::sim::System s;
    s.name = "test.open.releases";
    s.subsystem = "persist";
    s.group = jage::sim::Group::Input;
    s.order = 0;
    s.user = &client;
    s.main = [](ecs::World&, const jage::sim::Tick&, void* user) {
        Follower& f = *static_cast<Follower*>(user);
        for (const replication::ReceivedEvent& e : f.session.client()->received()) {
            if (e.type != jage::schema::type_hash_of<ZoneRelease>() || e.value.size() < sizeof(ZoneRelease)) continue;
            ZoneRelease z;
            std::memcpy(&z, e.value.data(), sizeof z);
            if (f.told.empty() || f.told.back() != z.sequence) f.told.push_back(z.sequence);
            ClientRelease mine;
            mine.sequence = z.sequence;
            std::memcpy(mine.world, z.world, sizeof mine.world);
            if (f.answer) (void)f.session.client()->send(mine);
        }
    };
    check(client.session.simulation().add(std::move(s), &error) != jage::sim::kNoSystem, error);
    r.join(client.session, {3, 9, 0});
    check(r.run({&client.session}, [&] { return client.told.size() == 1; }) && !r.world().alive(r.ship(client.session)), "a client is told release 1 and waits at the gate");
    client.answer = true;
    check(r.run({&client.session}, [&] { return r.world().alive(r.ship(client.session)); }), "a client that runs the release is admitted");
    std::string why;
    check(hosted->owner().patch_content("", why), "the game starts the patch from the settings' origin: " + why);
    check(!hosted->owner().patch_content("", why) && why == "a content patch is in flight", "one patch at a time: " + why);
    check(r.run({&client.session}, [&] { return client.told.size() == 2; }) && client.told == std::vector<std::uint64_t>{1, 2}, "the client is told release 2");
    check(r.world().alive(r.ship(client.session)) && save->contains("content/applied"), "it stays in play and the store knows the release");
    std::vector<platform::FileInfo> cached;
    check(platform::list_directory(platform::join(save->directory(), "content"), cached) && !cached.empty(), "the release's packages lie beside the store that names it");
}

// ZoneRefusalCode's C# enum is the C++ enum: every code zone_refusal_name knows has the entry of its value and name, and no other.
JAGE_TEST(hosted, the_refusal_codes_csharp_enum_matches_the_cpp_enum) {
    const jage::schema::Type* t = jage::schema::find_type("ZoneRefusalCode");
    check(t != nullptr, "ZoneRefusalCode is registered for the generated surface");
    if (t == nullptr) return;
    std::size_t named = 0;
    for (std::uint16_t code = 1; code < 16; ++code) {
        const std::string_view snake = zone_refusal_name(static_cast<ZoneRefusalCode>(code));
        if (snake.starts_with("reserved_")) continue;
        ++named;
        std::string pascal;
        bool up = true;
        for (const char ch : snake) {
            if (ch == '_') { up = true; continue; }
            pascal += up ? static_cast<char>(ch - 'a' + 'A') : ch;
            up = false;
        }
        const bool entry = std::any_of(t->enum_entries.begin(), t->enum_entries.end(), [&](const jage::schema::EnumEntry& e) { return e.value == code && e.name == pascal; });
        check(entry, "code " + std::to_string(code) + " (" + std::string(snake) + ") is the C# entry " + pascal);
    }
    check(named == t->enum_entries.size() && named == 12, "as many C# entries as named codes: " + std::to_string(t->enum_entries.size()) + " against " + std::to_string(named));
    const auto name = [](std::uint16_t code) { return zone_refusal_name(static_cast<ZoneRefusalCode>(code)); };
    check(name(0) == "none" && name(13) == "reserved_13" && name(15) == "reserved_15" && name(16) == "game_16" && name(23) == "game_23" && name(24) == "out_of_range",
          "a code no enumerator names is named by its range");
    bool unnamed = false;
    for (std::uint32_t code = 0; code <= 0xFFFF; ++code) unnamed = unnamed || name(static_cast<std::uint16_t>(code)) == "unknown";
    check(!unnamed, "no refusal code is named unknown");
}
