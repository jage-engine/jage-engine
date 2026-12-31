#include <climits>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/build/publish.hpp"
#include "jage/persist/hosted_world.hpp"
#include "jage/persist/kv.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/sim/sim.hpp"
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

// The smallest owner: the three functions without a default, every chunk its own and no records.
struct PlainOwner final : HostedWorld::Owner {
    KvStore* store = nullptr;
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
