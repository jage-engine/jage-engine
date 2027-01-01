#include <climits>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/build/publish.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/persist/hosted_world.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/server_events.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/network.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "streamed_world.hpp"

using namespace jage::persist;
using namespace jage::persist::test_detail;
namespace ecs = jage::ecs;
namespace platform = jage::platform;
namespace replication = jage::replication;
namespace scene = jage::scene;
namespace sim = jage::sim;
using jage::test::check;

namespace {

// The smallest owner: the three functions without a default, no records and every chunk its own but `others`.
struct PlainOwner final : HostedWorld::Owner {
    KvStore* store = nullptr;
    std::uint32_t others = jage::streaming::kNoChunk;
    [[nodiscard]] bool mine(std::uint32_t chunk) const override { return chunk != others; }
    std::vector<std::string> refused;
    void post(std::function<void()> fn) override {
        std::lock_guard lock(mutex);
        posted.push_back(std::move(fn));
    }
    void refuse_login(ecs::Entity, std::uint64_t, ZoneRefusalCode, const std::string& why) override { refused.push_back(why); }
    void commit_patch(KvBatch& batch, std::function<void(bool, const std::string&)> done) override {
        std::string error;
        const bool ok = store->commit(batch, error);
        if (done) done(ok, error);
    }
    void run() {
        std::vector<std::function<void()>> now;
        {
            std::lock_guard lock(mutex);
            now.swap(posted);
        }
        for (auto& fn : now) fn();
    }

private:
    std::mutex mutex;
    std::vector<std::function<void()>> posted;
};

// A server session on a stepped clock with a hosted world run by the rules of its header.
struct HostedRig {
    std::int64_t now = 1'000'000'000;
    std::unique_ptr<replication::Session> server;
    KvStore store;
    PlainOwner owner;
    HostedWorldCounters counters;
    HostedWorld world{owner, counters, "server coop"};

    HostedRig() {
        replication::SessionOptions so;
        so.role = replication::NetRole::Server;
        so.name = "coop";
        so.clock = [this] { return now; };
        server = std::make_unique<replication::Session>(so);
        owner.store = &store;
    }
    ~HostedRig() { world.stop(); }

    void add(const char* name, sim::Group group, int order, void (*fn)(ecs::World&, const sim::Tick&, void*)) {
        sim::System s;
        s.name = name;
        s.subsystem = "persist";
        s.group = group;
        s.order = order;
        s.main = fn;
        s.user = this;
        std::string error;
        check(server->simulation().add(std::move(s), &error) != sim::kNoSystem, error);
    }
    bool open(HostedWorldConfig config, const std::string& folder, const std::string& data, std::string& error) {
        scene::Project project;
        if (!store.open(data, error) || !project.open(folder, error) || !world.open(*server, std::move(config), project, &store, error)) return false;
        add("test.hosted.ops", sim::Group::Input, INT_MIN, [](ecs::World&, const sim::Tick& t, void* u) {
            auto& r = *static_cast<HostedRig*>(u);
            r.world.begin_step(t.step);
            r.owner.run();
            if (r.world.announces()) r.world.take_client_releases();
            if (r.world.content_missing()) r.world.retry_content();
        });
        add("test.hosted.stream", sim::Group::Input, INT_MIN + 1, [](ecs::World&, const sim::Tick& t, void* u) { static_cast<HostedRig*>(u)->world.stream(t); });
        add("test.hosted.border", sim::Group::Simulation, INT_MAX - 10, [](ecs::World&, const sim::Tick&, void* u) { static_cast<HostedRig*>(u)->world.border(); });
        add("test.hosted.commit", sim::Group::LateSimulation, -1001, [](ecs::World&, const sim::Tick& t, void* u) { static_cast<HostedRig*>(u)->world.commit_stream(t); });
        return true;
    }
    bool until(const std::function<bool()>& done) {
        for (const jage::test::HangDeadline wait; !done() && wait.open(); platform::sleep_ns(500'000)) {
            now += 33'333'334;
            server->update();
        }
        return done();
    }
};

HostedWorldConfig streamed_config(const std::string& root) {
    HostedWorldConfig c;
    c.world = "world";
    c.cache = platform::join(root, "content");
    c.spawn = jage::schema::Vec3{224, 0, 224};
    c.source.activate_radius = 0;
    c.source.load_radius = 1;
    c.source.linger_s = 0;
    c.streaming.lead_ticks = 30;
    return c;
}

// `project` copied to `next` with object-3 of chunk 000_000 three metres up: its StableId and its new height.
std::pair<std::uint64_t, float> moved_release(const std::string& project, const std::string& next) {
    std::string error;
    check(jage::test::copy_project(project, next, error), "the project copies: " + error);
    const std::string dir = platform::join(next, "scenes/world/chunks/000_000");
    scene::Document doc;
    std::vector<scene::Issue> issues;
    check(doc.load(dir, issues), "chunk 000_000 opens");
    const scene::Entity* found = doc.find_name("object-3");
    if (found == nullptr) return {};
    scene::Entity* e = doc.find(found->id);
    Value& y = e->components["Transform"].find("position")->as_array()[1];
    const auto moved = static_cast<float>(y.as_double() + 3.0);
    y = Value(static_cast<double>(moved));
    const std::uint64_t stable = e->stable;
    check(doc.save(dir, issues), "the moved object is written");
    return {stable, moved};
}

}  // namespace

JAGE_TEST(hosted, an_owner_of_the_three_pure_functions_streams_its_world_and_takes_a_patch) {
    const jage::test::TempDir dir("hosted-plain");
    const std::string root = dir.path(), project = streamed_project_in(root), next = platform::join(root, "next");
    const auto [stable, height] = moved_release(project, next);
    const std::string runtime = fake_runtime(platform::join(root, "runtime"), "test"), one = platform::join(root, "one"), two = platform::join(root, "two");
    if (stable == 0 || !server_build(project, runtime, one, 1) || !server_build(next, runtime, two, 2)) return;
    const std::string key = jage::build::SigningKey::development().public_hex(), origin = platform::join(root, "origin");
    jage::build::PublishReport published;
    std::string error;
    check(jage::build::publish_origin(two, two, key, origin, published, error), "release 2 is published: " + error);

    HostedRig r;
    HostedWorldConfig c = streamed_config(root);
    c.content_base = one;
    c.trusted_key = key;
    if (const bool open = r.open(std::move(c), project, platform::join(root, "store"), error); !open) { check(open, "the world opens: " + error); return; }
    ecs::World& w = r.server->world();
    check(r.until([&] { return !r.world.spawn_waits(); }) && !r.world.spawn_failed(), "the spawn's chunk activates");
    const std::size_t base = sources(w);
    const ecs::Entity login = w.create<scene::Transform>();
    std::string why;
    check(r.world.hold_pose(login, {32, 0, 32}, why) == HostedWorld::Pose::Waiting && sources(w) == base + 1, "a login waits for the chunk of its pose: " + why);
    check(r.until([&] { return r.world.pose_state(login, 0, why) == HostedWorld::Pose::Ready; }), "the chunk activates: " + why);
    const auto at = [&] {
        const ecs::Entity e = ecs::find_stable(w, stable);
        return w.alive(e) ? w.get_read<scene::Transform>(e)->position.y : 0.0f;
    };
    check(at() == height - 3.0f, "release 1 holds the object where it was");

    int ends = 0;
    bool patched = false;
    r.world.start_patch(origin, [&](bool ok, const Value&, const std::string& e) { ++ends; patched = ok; error = e; });
    std::string from;
    check(r.world.patching() && !r.world.patch_origin(origin, from, why) && why == "a content patch is in flight", "one patch at a time: " + why);
    check(r.until([&] { return ends != 0; }) && patched && ends == 1, "the patch ends once: " + error);
    check(at() == height && r.world.updater()->sequence() == 2 && r.store.contains("content/applied"), "the object of release 2 is in play and the store knows the release");
    check(r.world.patch_origin(origin, from, why) && r.owner.refused.empty(), "the next patch is admitted: " + why);
}

JAGE_TEST(hosted, a_second_pose_of_a_login_replaces_its_first) {
    const jage::test::TempDir dir("hosted-pose");
    const std::string root = dir.path(), project = streamed_project_in(root);
    HostedRig r;
    std::string error, why;
    if (const bool open = r.open(streamed_config(root), project, platform::join(root, "store"), error); !open) { check(open, "the world opens: " + error); return; }
    ecs::World& w = r.server->world();
    check(r.until([&] { return !r.world.spawn_waits(); }), "the spawn's chunk activates");
    const std::size_t base = sources(w);
    const ecs::Entity login = w.create<scene::Transform>();
    check(r.world.hold_pose(login, {32, 0, 32}, why) == HostedWorld::Pose::Waiting && r.world.hold_pose(login, {160, 0, 32}, why) == HostedWorld::Pose::Waiting, "both poses wait: " + why);
    check(sources(w) == base + 1, "one source is left, the second pose's");
    check(r.until([&] { return r.world.pose_state(login, 0, why) == HostedWorld::Pose::Ready; }) && r.world.residency()->activated(r.world.chunk_at({160, 0, 32})),
          "the wait ends with the second pose's chunk: " + why);
    r.world.drop_pose(login);
    check(sources(w) == base, "its source goes with the wait");
}

// Bug: an object marked for a chunk of another server was passed over without a word and searched for again in every step.
JAGE_TEST(hosted, an_object_in_a_chunk_of_another_server_is_named_once_and_not_kept) {
    struct Heard {
        std::vector<std::string> errors;
        Heard() { jage::core::set_diagnostic_listener(&on, this, nullptr); }
        ~Heard() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
        static void on(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity == jage::core::Severity::Error) static_cast<Heard*>(user)->errors.emplace_back(d.message);
        }
    };
    const jage::test::TempDir dir("hosted-others");
    const std::string root = dir.path(), project = streamed_project_in(root);
    HostedRig r;
    std::string error;
    if (const bool open = r.open(streamed_config(root), project, platform::join(root, "store"), error); !open) { check(open, "the world opens: " + error); return; }
    const std::uint32_t chunk = r.owner.others = r.world.chunk_at({224, 0, 224});
    check(r.until([&] { return !r.world.spawn_waits(); }) && r.world.residency()->activated(chunk), "the other server's chunk streams here");
    ecs::World& w = r.server->world();
    const ecs::Entity crate = w.create<scene::Transform, ZoneChunkObject>();
    w.get<scene::Transform>(crate)->position = {224, 0, 224};
    std::uint64_t captured = 0;
    const auto stored = [&] {
        KvBatch batch;
        captured = r.world.capture_states(batch, captured);
        check(r.store.commit(batch, error), "the capture is stored: " + error);
        return r.store.keys("chunkstate/").size();
    };
    {
        Heard heard;
        const std::uint64_t scans = r.counters.adopt_scans;
        for (int step = 0; step < 5; ++step) {
            r.now += 33'333'334;
            r.server->update();
            r.world.adopt_marked(jage::streaming::kNoChunk, false);
        }
        check(r.counters.adopt_failed == 1 && r.counters.adopt_scans == scans + 1, "five steps look at it once: " + std::to_string(r.counters.adopt_scans - scans) + " scans, " + std::to_string(r.counters.adopt_failed) + " failures");
        check(stored() == 0 && r.counters.adopt_failed == 1, "a capture keeps nothing of it");
        check(heard.errors.size() == 1 && heard.errors[0].find("chunk " + r.world.chunk_name(chunk) + " belongs to another server") != std::string::npos,
              std::to_string(heard.errors.size()) + " errors, the chunk named: " + (heard.errors.empty() ? std::string() : heard.errors[0]));
    }
    r.owner.others = jage::streaming::kNoChunk;
    check(stored() == 1 && w.alive(crate), "the same object in a chunk of this server is kept by the next capture");
}

JAGE_TEST(hosted, texts_name_the_server_by_the_first_word_of_its_label) {
    const jage::test::TempDir dir("hosted-label");
    const std::string root = dir.path(), project = streamed_project_in(root);
    HostedRig r;
    std::string error, from;
    check(!r.world.set_layer("vegetation", "unloaded", error) && error == "server coop streams no world", "before open: " + error);
    HostedWorldConfig c = streamed_config(root);
    c.world = "nowhere";
    check(!r.open(std::move(c), project, platform::join(root, "store"), error) && error == "the server's project has no document nowhere", "a missing document: " + error);
}

JAGE_TEST(hosted, a_client_follows_a_handover_to_the_web_endpoint_it_names) {
    namespace net = jage::net;
    const auto ticket = [](const replication::Session& server, std::uint64_t client_id) {
        std::array<std::uint8_t, net::kConnectTokenBytes> token{};
        const net::Address at = server.listen_address();
        net::TokenRequest r;
        r.client_id = client_id;
        r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
        r.expire_seconds = r.timeout_seconds = jage::test::kNetworkBudgetSeconds;
        r.servers = std::span<const net::Address>(&at, 1);
        r.key_id = replication::kLocalKeyId;
        check(net::issue_connect_token(replication::local_token_key(), r, token), "a ticket is issued");
        return token;
    };
    std::string error;
    std::vector<std::unique_ptr<replication::Session>> servers;
    for (const char* name : {"west", "east"}) {
        replication::SessionOptions so;
        so.role = replication::NetRole::Server;
        so.name = name;
        so.web.websocket = std::uint16_t{0};
        so.web.options.hosts = {"*"};
        so.web.options.origins = {"*"};
        servers.push_back(std::make_unique<replication::Session>(so));
        check(servers.back()->listen(net::Address::ipv4(127, 0, 0, 1, 0), error) && servers.back()->web_endpoints().size() == 1, "a server listens: " + error);
    }
    replication::Session &west = *servers[0], &east = *servers[1];
    replication::SessionOptions co;
    co.role = replication::NetRole::Client;
    replication::Session client(co);
    follow_handovers(client);
    check(client.connect_web(west.web_endpoints().front(), ticket(west, 600), error), "the client connects: " + error);
    client.world().add(client.client()->connection(), ecs::type_id<replication::NetInGame>());
    const auto joins = [&](replication::Session& server) {
        const auto in = [&] { return server.transport_server()->client_count() == 1 && client.transport_client()->state() == net::ClientState::Connected && client.client()->synchronised(); };
        for (const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; platform::monotonic_ns() < end && !in();) {
            west.update();
            east.update();
            client.update();
            platform::sleep_ns(1'000'000);
        }
        return in();
    };
    check(joins(west), "it plays on the first server");
    const ecs::Entity connection = client.client()->connection();
    ZoneHandover grant;
    const auto token = ticket(east, 601);
    std::vector<std::uint8_t> both(token.begin(), token.end());
    for (const char c : east.web_endpoints().front()) both.push_back(static_cast<std::uint8_t>(c));
    set_payload(grant.bytes, both);
    ecs::Entity there;
    for (std::int32_t id = 1; id < 8 && !there.valid(); ++id) there = west.server()->connection(id);
    check(there.valid() && west.server()->send(grant, there, true), "the grant is sent");
    check(joins(east) && client.client()->connection() == connection && jage::net::is_web_address(client.transport_client()->server_address()), "it plays on the second server, on the same connection and over a web session");
}
