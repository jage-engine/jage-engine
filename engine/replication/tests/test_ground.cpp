// Predicted characters on streamed ground: the motor on the client package's colliders, corrections faded, under latency and loss.
#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/simulator.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/character.hpp"
#include "jage/replication/ground.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

using namespace jage::replication;
namespace ecs = jage::ecs;
namespace sc = jage::scene;
namespace st = jage::streaming;
namespace ph = jage::physics;
namespace p = jage::platform;
namespace sim = jage::sim;
using jage::test::check;

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;

// The engine's ground scene with replication.ground's rules: four 64 m chunks in a row, players spawned in a row at x 16 and sprinting
// east along a wave with a jump every 70 ticks, shoved every 150 ticks (every third hard), teleported once, at rest from tick 990.
GroundBenchRules ground_rules() {
    GroundBenchRules r;
    r.push_every = 150;
    r.shove = 2.5f;
    r.hard_shove = 6.0f;
    r.teleport_at = 600;
    r.stop_at = 990;
    r.steer = GroundSteer::EastWave;
    r.rows = 3;
    r.spawn = {16, 0, 24};
    r.server_follows_bodies = true;
    return r;
}

// a client's Presentation probe: its body as the frame draws it
struct Probe {
    std::unique_ptr<ecs::Query> owned;
    sc::Transform drawn{};
    bool drew = false;
};

void probe(ecs::World&, const sim::Tick&, void* user) {
    auto& s = *static_cast<Probe*>(user);
    s.owned->each_chunk([&](ecs::ChunkView& v) {
        if (v.count == 0) return;
        s.drawn = v.get_read<sc::Transform>()[0];
        s.drew = true;
    });
}

void add(Session& session, std::string_view name, sim::Group group, std::int32_t order, void (*fn)(ecs::World&, const sim::Tick&, void*), void* user) {
    sim::System sys;
    sys.name = name;
    sys.subsystem = "net";
    sys.group = group;
    sys.order = order;
    sys.main = fn;
    sys.user = user;
    (void)session.simulation().add(std::move(sys));
}

ecs::Entity owned_body(Session& client) {
    ecs::Entity out{};
    ecs::Query q(client.world(), ecs::QueryDesc{{ecs::type_id<ph::CharacterMotor>(), ecs::type_id<NetOwnedLocally>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) out = v.entities()[0]; });
    return out;
}

ecs::Entity server_body(Session& server, std::int32_t owner) {
    ecs::Entity out{};
    ecs::Query q(server.world(), ecs::QueryDesc{{ecs::type_id<ph::CharacterMotor>(), ecs::type_id<NetOwner>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (v.get_read<NetOwner>()[i].connection == owner) out = v.entities()[i];
    });
    return out;
}

// Off the ground: no floor within 50 m under a point 1 m over the feet, or the floor more than 0.3 m over them.
bool off_ground(ecs::World& w, const sc::Transform& t) {
    ph::Hit hit;
    ph::QueryFilter f;
    f.kinematics = false;
    f.dynamics = false;
    if (!ph::raycast(w, {t.position.x, t.position.y + 1, t.position.z}, {0, -1, 0}, 50, hit, f)) return true;
    return hit.point.y > t.position.y + 0.3f;
}

struct Condition {
    const char* name;
    double rtt_ms, loss;
    bool fade = true;
    double inputs_after_lock_s = -1;  // the own body takes inputs only this long after the client's count first locked
};

struct Outcome {
    double corrections_per_s = 0, correction_max = 0, presented_step_max = 0, server_tick_ms = 0;
    std::uint64_t corrections = 0, early = 0, resimulated = 0, snaps = 0, fade_frames = 0, fade_ns = 0, inputs_missing = 0, inputs_late = 0;
    std::uint32_t off_client = 0, off_server = 0, borders = 0;
    std::uint64_t datagrams = 0, lost = 0;
    double end_gap = 0, drawn_error = 0, slack_min = 1e9;
    double slack_after_command = 1e9;  // from 3 s after each client's first command
    std::uint32_t locked = 0, inputs_after_lock = 0;  // clients whose count locked; of them, those whose first input came after the lock
    std::uint64_t slack_readings = 0;  // frames whose slack was read from 3 s after the client's first command
    std::uint64_t step_pairs = 0;      // after the first second
    std::uint64_t drawn_frames = 0;
    bool held = false;
};

Outcome run(const GroundScene& gw, const Condition& c) {
    Outcome out;
    std::int64_t now = 0;
    const GroundBenchRules rules = ground_rules();
    LocalHostOptions o;
    o.clients = 2;
    o.clock = [&] { return now; };
    o.server.enter_radius = 104;
    o.server.leave_radius = 120;
    o.server.world = &gw.server;
    if (!c.fade) o.client.correction_fade = 0;
    o.client.draw_between_steps = false;  // the offset is measured on the steps' poses; replication.frames draws between them
    std::string error;
    bool installed = true;
    std::unordered_map<const Session*, Probe*> states;
    std::vector<std::unique_ptr<Probe>> probes;
    o.setup = [&](Session& s) {
        installed = install_ground_bench(s, gw, rules, error) && installed;
        if (s.client() == nullptr) return;
        auto& pr = probes.emplace_back(std::make_unique<Probe>());
        pr->owned = std::make_unique<ecs::Query>(s.world(), ecs::QueryDesc{{ecs::type_id<CharacterCommand>(), ecs::type_id<sc::Transform>(), ecs::type_id<NetOwnedLocally>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        add(s, "ground.probe", sim::Group::Presentation, 0, &probe, pr.get());
        states[&s] = pr.get();
    };
    LocalHost host(o);
    const auto auto_targets = [](Session& s, bool on) {
        ecs::Query q(s.world(), ecs::QueryDesc{{ecs::type_id<NetAutoCommandTarget>()}, {}, {}, {}, true});
        q.each_chunk([&](ecs::ChunkView& v) { for (NetAutoCommandTarget& t : v.get<NetAutoCommandTarget>()) t.enabled = on; });
    };
    std::vector<std::int64_t> lock_at(host.client_count(), -1), command_at(host.client_count(), -1);
    std::vector<std::uint64_t> pairs_at_1s(host.client_count(), 0);
    std::vector<bool> given(host.client_count(), c.inputs_after_lock_s < 0);
    for (std::size_t i = 0; i < host.client_count(); ++i)
        if (!given[i]) auto_targets(host.client(i), false);
    if (!installed) {
        std::printf("    %s\n", error.c_str());
        return out;
    }
    jage::net::SimProfile way;
    way.latency_ms = c.rtt_ms / 2;
    way.loss = c.loss;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    std::vector<std::uint32_t> at(host.client_count(), st::kNoChunk);
    double server_ms = 0;
    const std::int64_t moving_until = static_cast<std::int64_t>(rules.stop_at) * 1'000'000'000 / 30;
    // before the first shove only the spawn corrects; the slack is read once the clock has settled
    const std::int64_t before_shove = static_cast<std::int64_t>(rules.push_every) * 1'000'000'000 / 30 - 500'000'000, settled = 3'000'000'000;
    while (now < moving_until + 4'000'000'000) {
        now += kFrame;
        for (std::size_t i = 0; i < host.client_count(); ++i) {
            Probe* st = states[&host.client(i)];
            st->drew = false;
            if (!given[i] && lock_at[i] >= 0 && now >= lock_at[i] + static_cast<std::int64_t>(c.inputs_after_lock_s * 1e9)) {
                auto_targets(host.client(i), true);
                given[i] = true;
            }
            host.client(i).update(now);
            const ClientStats& cs = host.client(i).client()->stats();
            if (lock_at[i] < 0 && cs.clock_locked) lock_at[i] = now;
            if (command_at[i] < 0 && cs.command_groups > 0) command_at[i] = now;
            if (now <= 1'000'000'000) pairs_at_1s[i] = cs.step_pairs;
            if (command_at[i] >= 0 && now >= command_at[i] + 3'000'000'000 && now < moving_until) {
                out.slack_after_command = std::min(out.slack_after_command, cs.command_slack);
                ++out.slack_readings;
            }
        }
        const std::int64_t s0 = p::monotonic_ns();
        host.server().update(now);
        server_ms += static_cast<double>(p::monotonic_ns() - s0) / 1e6;
        for (std::size_t i = 0; i < host.client_count(); ++i) {
            Session& cl = host.client(i);
            if (now >= before_shove && now - kFrame < before_shove) out.early += cl.client()->stats().corrections;
            if (now >= settled && now < moving_until) out.slack_min = std::min(out.slack_min, cl.client()->stats().command_slack);
            const ecs::Entity mine = owned_body(cl);
            if (!cl.world().alive(mine)) continue;
            const sc::Transform shown = *cl.world().get_read<sc::Transform>(mine);
            sc::Transform t = shown;
            (void)cl.client()->simulated_pose(mine, t);
            if (off_ground(cl.world(), t)) ++out.off_client;
            // drawn as simulated plus the offset, and the drawn pose still there after the update for the renderer
            if (const Probe* st = states[&cl]; st != nullptr && st->drew) {
                const sc::LocalToWorld* l2w = cl.world().get_read<sc::LocalToWorld>(mine);
                const jage::schema::Vec3 lp = l2w != nullptr ? l2w->position() : jage::schema::Vec3{};
                out.drawn_error = std::max(out.drawn_error, static_cast<double>(std::fabs(shown.position.x - st->drawn.position.x) + std::fabs(shown.position.y - st->drawn.position.y) +
                                                                                std::fabs(shown.position.z - st->drawn.position.z) + std::fabs(lp.x - st->drawn.position.x) +
                                                                                std::fabs(lp.y - st->drawn.position.y) + std::fabs(lp.z - st->drawn.position.z)));
                jage::schema::Vec3 off{};
                jage::schema::Quat rot{};
                (void)cl.client()->correction_offset(mine, off, rot);
                const float dx = st->drawn.position.x - (t.position.x + off.x), dy = st->drawn.position.y - (t.position.y + off.y), dz = st->drawn.position.z - (t.position.z + off.z);
                const jage::schema::Quat want{rot.w * t.rotation.x + rot.x * t.rotation.w + rot.y * t.rotation.z - rot.z * t.rotation.y,
                                              rot.w * t.rotation.y - rot.x * t.rotation.z + rot.y * t.rotation.w + rot.z * t.rotation.x,
                                              rot.w * t.rotation.z + rot.x * t.rotation.y - rot.y * t.rotation.x + rot.z * t.rotation.w,
                                              rot.w * t.rotation.w - rot.x * t.rotation.x - rot.y * t.rotation.y - rot.z * t.rotation.z};
                const float dot = std::fabs(want.x * st->drawn.rotation.x + want.y * st->drawn.rotation.y + want.z * st->drawn.rotation.z + want.w * st->drawn.rotation.w);
                out.drawn_error = std::max(out.drawn_error, static_cast<double>(std::sqrt(dx * dx + dy * dy + dz * dz)) + static_cast<double>(1 - std::min(1.0f, dot)));
                if (off.x != 0 || off.y != 0 || off.z != 0) ++out.drawn_frames;
            }
            const std::uint32_t chunk = gw.client.locate(static_cast<double>(t.position.x), static_cast<double>(t.position.y), static_cast<double>(t.position.z));
            if (at[i] != st::kNoChunk && chunk != at[i]) ++out.borders;
            at[i] = chunk;
            const ecs::Entity theirs = server_body(host.server(), cl.client()->connection_id());
            if (host.server().world().alive(theirs) && off_ground(host.server().world(), *host.server().world().get_read<sc::Transform>(theirs))) ++out.off_server;
        }
    }
    const double seconds = static_cast<double>(rules.stop_at) / 30.0;
    out.held = true;
    for (std::size_t i = 0; i < host.client_count(); ++i) {
        Session& cl = host.client(i);
        const ClientStats& s = cl.client()->stats();
        out.corrections += s.corrections;
        out.resimulated += s.resimulated_ticks;
        out.snaps += s.correction_snaps;
        out.fade_frames += s.fade_frames;
        out.fade_ns += s.fade_ns;
        out.correction_max = std::max(out.correction_max, s.correction_max);
        if (const jage::net::SimulatedLink* link = host.link(i)) {
            const jage::net::SimStats up = link->outgoing_stats(), down = link->incoming_stats();
            out.datagrams += up.sent + down.sent;
            out.lost += up.lost + down.lost;
        }
        out.presented_step_max = std::max(out.presented_step_max, s.presented_step_max);
        const ecs::Entity mine = owned_body(cl), theirs = server_body(host.server(), cl.client()->connection_id());
        if (!cl.world().alive(mine) || !host.server().world().alive(theirs)) {
            out.held = false;
            continue;
        }
        const auto a = cl.world().get_read<sc::Transform>(mine)->position, b = host.server().world().get_read<sc::Transform>(theirs)->position;
        out.end_gap = std::max(out.end_gap, static_cast<double>(std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z))));
        jage::schema::Vec3 off{};
        jage::schema::Quat rot{};
        if (cl.client()->correction_offset(mine, off, rot) && (off.x != 0 || off.y != 0 || off.z != 0)) out.held = false;
    }
    for (std::size_t i = 0; i < host.client_count(); ++i) {
        out.step_pairs += host.client(i).client()->stats().step_pairs - pairs_at_1s[i];
        out.locked += lock_at[i] >= 0 ? 1 : 0;
        out.inputs_after_lock += lock_at[i] >= 0 && command_at[i] > lock_at[i] ? 1 : 0;
    }
    if (c.inputs_after_lock_s >= 0)
        std::printf("    inputs %.1f s after the lock: locks at %.2f and %.2f s, first inputs at %.2f and %.2f s; step pairs %llu after the first second; slack from 3 s after the first command at least %.2f\n",
                    c.inputs_after_lock_s, static_cast<double>(lock_at[0]) / 1e9, static_cast<double>(lock_at[1]) / 1e9, static_cast<double>(command_at[0]) / 1e9,
                    static_cast<double>(command_at[1]) / 1e9, static_cast<unsigned long long>(out.step_pairs), out.slack_after_command);
    out.corrections_per_s = static_cast<double>(out.corrections) / (seconds * static_cast<double>(host.client_count()));
    const ServerStats& ss = host.server().server()->stats();
    out.inputs_missing = ss.inputs_missing;
    out.inputs_late = ss.inputs_late;
    out.server_tick_ms = server_ms / static_cast<double>(std::max<std::uint64_t>(1, host.server().steps()));
    std::printf("    %-22s rtt %3.0f ms loss %2.0f %%: %.3f corrections/s (%llu), %llu ticks resimulated, largest jump %.3f m, presented step max %.4f m, %llu shown at once, "
                "fading %llu frames at %.0f ns, inputs missing %llu late %llu, %llu corrections before the first shove, command slack at least %.2f ticks, %u frames off the ground (client) %u (server), %u borders, end gap %.4f m, server %.3f ms a tick, %llu of %llu datagrams lost\n",
                c.name, c.rtt_ms, c.loss * 100, out.corrections_per_s, static_cast<unsigned long long>(out.corrections), static_cast<unsigned long long>(out.resimulated),
                out.correction_max, out.presented_step_max, static_cast<unsigned long long>(out.snaps), static_cast<unsigned long long>(out.fade_frames),
                out.fade_frames == 0 ? 0.0 : static_cast<double>(out.fade_ns) / static_cast<double>(out.fade_frames), static_cast<unsigned long long>(out.inputs_missing),
                static_cast<unsigned long long>(out.inputs_late), static_cast<unsigned long long>(out.early), out.slack_min, out.off_client, out.off_server, out.borders, out.end_gap, out.server_tick_ms,
                static_cast<unsigned long long>(out.lost), static_cast<unsigned long long>(out.datagrams));
    return out;
}

struct Jobs {
    bool owned = false;
    Jobs() { if (!jage::jobs::started()) { jage::jobs::start(); owned = true; } }
    ~Jobs() { if (owned) jage::jobs::stop(); }
};

}  // namespace

JAGE_TEST(ground, a_predicted_character_on_streamed_ground_corrects_without_a_visible_snap) {
    const Jobs jobs;
    GroundScene gw;
    std::string error;
    const jage::test::TempDir dir("replication-ground", false);
    { const bool held = gw.make(dir.path(), GroundLayout::row_of_four(), error); check(held, "the streamed world packs"); if (!held) { std::printf("    %s\n", error.c_str()); return; } }
    // the stated bound: a fading offset moves the presented body at most correction_speed per second, 5 cm a frame at 60 Hz
    const ClientConfig defaults;
    const double bound = static_cast<double>(defaults.correction_speed) / 60.0 + 1e-4;
    const GroundBenchRules rules = ground_rules();
    std::uint64_t pushes = 0;
    for (std::uint32_t t = rules.push_every; t < rules.stop_at; t += rules.push_every) pushes += t != rules.teleport_at ? 1 : 0;
    const Condition conditions[] = {{"50 ms, 1 %", 50, 0.01}, {"50 ms, 5 %", 50, 0.05}, {"100 ms, 1 %", 100, 0.01}, {"100 ms, 5 %", 100, 0.05}, {"400 ms, 1 %", 400, 0.01}, {"400 ms, 5 %", 400, 0.05},
                                    {"200 ms, 1 %", 200, 0.01}, {"200 ms, 5 %", 200, 0.05}, {"d21: 100 ms, 2 %", 100, 0.02}};
    for (const Condition& c : conditions) {
        const Outcome o = run(gw, c);
        check(o.held, "both clients end with their bodies, the offsets faded out");
        check(o.off_client == 0 && o.off_server == 0, "no body leaves the streamed ground, on the client's package colliders or the server's");
        check(o.borders >= 4, "the bodies cross chunk borders");
        check(o.corrections > 0 && o.correction_max > 0, "the server's shoves correct the prediction");
        check(o.presented_step_max <= bound, "no faded correction moves the presented body further than the stated bound in a frame");
        check(o.snaps == 2, "the teleport, and nothing else, is beyond the snap distance: shown at once on each client");
        check(o.drawn_frames > 0 && o.drawn_error < 1e-4, "each frame draws the simulated pose plus the offset, and the renderer finds the drawn pose after the update");
        check(o.presented_step_max > 0.99 * (bound - 1e-4), "the hard shove's jump is faded at the stated speed");
        check(o.end_gap < 0.02, "at rest each client's body stands where the server's does");
        check(o.corrections_per_s < 1.0, "fewer than one correction per second per client (D21 section 7)");
        check(o.early == 2, "before the first shove each client corrects once, at its spawn: a replayed tick without the client's input takes the server's neutral one");
        check(o.slack_min >= 1, "the command slack stays at least a tick at every round trip, so a lost command's next copy arrives in time");
        check(o.corrections <= 2 * (pushes + 2) + 1, "every correction is the spawn, a shove or the teleport, one lost input aside");
        check(o.lost > 0 && static_cast<double>(o.lost) < 2 * c.loss * static_cast<double>(o.datagrams), "the links lose datagrams at about their rate");
    }
    // without fading the same jumps are drawn whole
    const Outcome raw = run(gw, Condition{"d21, no fading", 100, 0.02, false});
    check(raw.snaps == raw.corrections && raw.presented_step_max == 0, "without fading every correction is shown at once");
    // the server's cost of a character: one motor step on the streamed ground's static blocks
    {
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 0;
        o.clock = [&] { return now; };
        o.server.world = &gw.server;
        bool installed = true;
        o.setup = [&](Session& s) { installed = install_ground_bench(s, gw, ground_rules(), error) && installed; };
        LocalHost host(o);
        check(installed, "a server alone installs");
        ecs::World& w = host.server().world();
        ph::Hit ground;
        for (int i = 0; i < 600 && !ph::raycast(w, {16, 200, 32}, {0, -1, 0}, 400, ground); ++i) {
            now += kFrame * 2;
            host.update(now);
        }
        std::vector<ecs::Entity> bodies;
        for (int i = 0; i < 75; ++i) {
            const ecs::Entity e = host.server().server()->spawn(ground_walker_type(), 0);
            ph::Hit hit;
            const float x = 8 + static_cast<float>(i % 15) * 3, z = 12 + static_cast<float>(i / 15) * 8;
            if (ph::raycast(w, {x, 200, z}, {0, -1, 0}, 400, hit)) w.get<sc::Transform>(e)->position = {x, hit.point.y + 0.05f, z};
            bodies.push_back(e);
        }
        // the server's whole tick with 75 characters stepped by net.character.motor on their commands
        for (const ecs::Entity e : bodies) {
            CharacterCommand* c = w.get<CharacterCommand>(e);
            c->y = 1;
            c->yaw = 90;
            c->gait = 2;
        }
        const std::uint64_t steps0 = host.server().steps();
        const std::int64_t u0 = p::monotonic_ns();
        for (int k = 0; k < 300; ++k) {
            now += kFrame * 2;
            host.update(now);
        }
        const double tick_ms = static_cast<double>(p::monotonic_ns() - u0) / 1e6 / static_cast<double>(std::max<std::uint64_t>(1, host.server().steps() - steps0));
        std::printf("    server tick with 75 characters walking (net.character.motor, capture, no connection): %.3f ms\n", tick_ms);
        ph::MotorInput run_in;
        run_in.y = 1;
        run_in.yaw = 270;
        const std::int64_t t0 = p::monotonic_ns();
        for (int k = 0; k < 300; ++k)
            for (const ecs::Entity e : bodies) (void)ph::motor_step(w, e, run_in, 1.0f / 30.0f);
        const double ns = static_cast<double>(p::monotonic_ns() - t0) / (300.0 * 75.0);
        std::printf("    server motor: %.0f ns per character and tick (75 characters, 300 ticks at 30 Hz), %.3f ms a tick for 75\n", ns, ns * 75 / 1e6);
        check(ns > 0, "the motor step is measured");
    }
}

// A replay's cost on the ground scene: a 2 s round trip and a shove every 2 s make each correction replay about 64 ticks; the client's
// net.repl.client.predict zone of each such frame over its replayed ticks, scaled to 64. A replayed tick poses only the bodies that moved.
JAGE_TEST(ground, a_long_replay_costs_its_motor_steps_and_no_walk_over_every_collider) {
    const Jobs jobs;
    GroundScene gw;
    std::string error;
    const jage::test::TempDir dir("replication-ground-replay", false);
    { const bool held = gw.make(dir.path(), GroundLayout::row_of_four(), error); check(held, "the streamed world packs"); if (!held) { std::printf("    %s\n", error.c_str()); return; } }
    GroundBenchRules rules = ground_rules();
    rules.push_every = 60;
    rules.teleport_at = 0;
    rules.stop_at = 0;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.clock = [&] { return now; };
    o.server.enter_radius = 104;
    o.server.leave_radius = 120;
    o.server.world = &gw.server;
    o.client.max_resimulation = 96;
    o.client.prediction_history = 128;
    bool installed = true;
    o.setup = [&](Session& s) { installed = install_ground_bench(s, gw, rules, error) && installed; };
    LocalHost host(o);
    check(installed, "the ground scene installs");
    if (!installed) return;
    jage::net::SimProfile way;
    way.latency_ms = 1000;
    (void)host.set_profile(0, way, way);
    ClientReplication& client = *host.client(0).client();
    double ns = 0;
    std::uint64_t ticks = 0, replays = 0;
    while (now < 40'000'000'000) {
        now += kFrame;
        const std::uint64_t corrections = client.stats().corrections, replayed = client.stats().resimulated_ticks;
        host.client(0).update(now);
        host.server().update(now);
        const std::uint64_t r = client.stats().resimulated_ticks - replayed;
        if (client.stats().corrections != corrections + 1 || r < 48) continue;
        const std::int64_t zone = jage::core::latest_value("net.repl.client.predict", false);
        if (zone <= 0) continue;
        ns += static_cast<double>(zone);
        ticks += r;
        ++replays;
    }
    const double per_tick = ticks == 0 ? 0.0 : ns / static_cast<double>(ticks);
    // what a sync before each replayed tick cost on top: 64 syncs of the client's physics with nothing changed
    const std::int64_t s0 = p::monotonic_ns();
    for (int i = 0; i < 64; ++i) ph::sync(host.client(0).world());
    const double syncs_ms = static_cast<double>(p::monotonic_ns() - s0) / 1e6;
    const ph::Stats bodies = ph::stats(host.client(0).world());
    std::printf("    a 64-tick replay on the ground scene: %.3f ms (%llu replays of %.1f ticks on average, %.0f ns a replayed tick); 64 syncs of the client's physics "
                "(%u bodies, %u static block bodies) %.3f ms\n",
                per_tick * 64 / 1e6, static_cast<unsigned long long>(replays), replays == 0 ? 0.0 : static_cast<double>(ticks) / static_cast<double>(replays), per_tick,
                bodies.bodies, bodies.block_bodies, syncs_ms);
    check(replays >= 5, "the shoves replay about 64 ticks each, timed by the client's predict zone");
}

// A body that takes the client's inputs 2 s after its count first locked, 400 ms round trip, 5 % loss: the lock formed before any
// command, the first slack reading is answered by a lattice step, and from 3 s after the first command the slack stays at least a tick.
JAGE_TEST(ground, a_body_that_takes_inputs_after_the_lock_keeps_its_command_slack) {
    const Jobs jobs;
    GroundScene gw;
    std::string error;
    const jage::test::TempDir dir("replication-ground-late", false);
    { const bool held = gw.make(dir.path(), GroundLayout::row_of_four(), error); check(held, "the streamed world packs"); if (!held) { std::printf("    %s\n", error.c_str()); return; } }
    Condition c{"400 ms, 5 %, late body", 400, 0.05};
    c.inputs_after_lock_s = 2;
    const Outcome o = run(gw, c);
    check(o.locked == 2, "both clients' counts lock");
    check(o.inputs_after_lock == 2, "each client's first input comes after its lock");
    check(o.slack_readings > 0, "the slack is read from 3 s after the first command");
    check(o.step_pairs == 0, "no step pair after the first second");
    check(o.inputs_late == 0, "no input arrives late");
    check(o.slack_after_command >= 1, "from 3 s after the first command the slack stays at least a tick");
}

namespace {

struct GroundPair {
    Jobs jobs;
    jage::test::TempDir dir{"replication-residency", false};
    GroundScene scene;
    std::string error;
    std::int64_t now = 0;
    st::Residency* server = nullptr;
    st::Residency* client = nullptr;
    std::unique_ptr<LocalHost> host;
    ecs::Entity mine{};
    float before_y = 0, before_velocity = 0;
    int waiting = 0, drift = 0, running = 0;
    std::size_t server_limit = st::kMaxStaticPromotions;
    bool client_pends = false;  // the client's frames go on while its chunks are not there

    static void before(ecs::World& w, const sim::Tick&, void* user) {
        auto& g = *static_cast<GroundPair*>(user);
        if (!w.alive(g.mine)) return;
        g.before_y = w.get_read<sc::Transform>(g.mine)->position.y;
        g.before_velocity = w.get_read<ph::CharacterMotor>(g.mine)->vertical_velocity;
    }

    static void after(ecs::World& w, const sim::Tick&, void* user) {
        auto& g = *static_cast<GroundPair*>(user);
        if (!w.alive(g.mine)) return;
        const auto& m = *w.get_read<ph::CharacterMotor>(g.mine);
        const auto y = w.get_read<sc::Transform>(g.mine)->position.y;
        if (g.client->activated(0)) {
            if (m.grounded || y != g.before_y) ++g.running;
        } else {
            ++g.waiting;
            if (y != g.before_y || m.vertical_velocity != g.before_velocity) ++g.drift;
        }
    }

    bool start() {
        if (!scene.make(dir.path(), GroundLayout::row_of_four(), error)) return false;
        LocalHostOptions options;
        options.clients = 1;
        options.clock = [&] { return now; };
        options.setup = [&](Session& s) {
            const bool authority = s.server() != nullptr;
            auto& w = s.world();
            auto residency = std::make_shared<st::Residency>();
            st::PackageReader reader;
            reader.context = authority ? &scene.server_paths : &scene.client_paths;
            reader.read = [](void* data, std::uint32_t c, std::vector<std::uint8_t>& out, std::string&) {
                const auto& paths = *static_cast<const std::vector<std::string>*>(data);
                return c < paths.size() && p::read_file(paths[c], out);
            };
            auto profile = authority ? st::ResidencyProfile::server() : st::ResidencyProfile::client();
            if (!client_pends || authority) profile.late = st::LatePolicy::Wait;  // the tick is the clock here
            profile.lead_ticks = 2;
            if (authority) profile.promotion_limit = server_limit;
            if (!residency->attach(w, authority ? scene.server : scene.client, reader, profile, error)) return;
            (authority ? server : client) = residency.get();
            s.attach(std::move(residency));
            GhostConfig g;
            g.name = "ground.bench.walker";
            g.mode = NetGhostMode::OwnerPredicted;
            g.always_relevant = true;
            const auto prefab = w.create<sc::Transform, ph::CharacterMotor, CharacterCommand, NetAutoCommandTarget, NetOwner>();
            w.get<ph::CharacterMotor>(prefab)->statics_only = true;
            if (authority) check(s.server()->register_prefab(prefab, g), "server walker");
            else {
                check(s.client()->register_prefab(prefab, g), "client walker");
                add(s, "ground.before", sim::Group::Predicted, -1, &before, this);
                add(s, "ground.after", sim::Group::Predicted, 1, &after, this);
                w.add(s.client()->connection(), ecs::type_id<NetInGame>());
            }
        };
        host = std::make_unique<LocalHost>(options);
        return server != nullptr && client != nullptr;
    }

    void advance(int frames) {
        for (int i = 0; i < frames; ++i) host->update(now += kFrame);
    }

    void activate(Session& s, st::Residency& r) {
        auto& w = s.world();
        const auto source = w.create<st::StreamingSource, sc::LocalToWorld>();
        w.get<st::StreamingSource>(source)->activate_radius = 4;
        w.get<st::StreamingSource>(source)->load_radius = 4;
        for (std::uint64_t t = 1; t <= 12; ++t) { r.update(w, t); r.commit(w, t); }
        check(r.activated(0), "the first chunk activated");
    }
};

}  // namespace

JAGE_TEST(ground, the_received_walker_waits_for_each_ends_ground) {
    GroundPair g;
    if (!g.start()) { check(false, g.error); return; }
    g.advance(60);
    auto& server = g.host->server();
    auto& client = g.host->client(0);
    const auto body = server.server()->spawn(ground_walker_type(), client.client()->connection_id());
    server.world().get<sc::Transform>(body)->position = {16, 40, 24};
    g.advance(30);
    const auto mine = owned_body(client);
    if (!client.world().alive(mine)) { check(false, "client received its walker"); return; }
    check(server.world().get_read<sc::Transform>(body)->position.y == 40, "server holds a walker above an inactive chunk");
    check(client.world().get_read<ph::CharacterMotor>(mine)->vertical_velocity == 0, "prediction did not start a fall");
    g.mine = mine;
    g.activate(server, *g.server);
    ph::Hit floor;
    if (!ph::raycast(server.world(), {16, 400, 24}, {0, -1, 0}, 800, floor)) { check(false, "server ground"); return; }
    server.world().get<sc::Transform>(body)->position.y = floor.point.y + 2;
    g.advance(90);
    check(server.world().get_read<ph::CharacterMotor>(body)->grounded, "the server resumed and landed");
    check(g.waiting > 0 && g.drift == 0, "prediction preserved the received pose and speed until client activation");
    g.activate(client, *g.client);
    g.advance(120);
    const auto& m = *client.world().get_read<ph::CharacterMotor>(mine);
    std::printf("    floor %.3f, server %.3f, client %.3f, speed %.3f, %d waiting, %d changed, %d active steps\n",
                static_cast<double>(floor.point.y), static_cast<double>(server.world().get_read<sc::Transform>(body)->position.y),
                static_cast<double>(client.world().get_read<sc::Transform>(mine)->position.y), static_cast<double>(m.vertical_velocity), g.waiting, g.drift, g.running);
    check(g.running > 0 && m.grounded, "the owner resumed on the terrain");
}

// A connected client whose ground is late: its player follows the server and never falls, the session goes on, and prediction takes over
// once the ground is there.
JAGE_TEST(ground, a_connected_client_with_a_late_chunk_follows_the_server_and_predicts_once_its_ground_is_there) {
    GroundPair g;
    g.client_pends = true;
    if (!g.start()) { check(false, g.error); return; }
    g.advance(60);
    auto& server = g.host->server();
    auto& client = g.host->client(0);
    g.activate(server, *g.server);
    ph::Hit floor;
    if (!ph::raycast(server.world(), {16, 400, 24}, {0, -1, 0}, 800, floor)) { check(false, "server ground"); return; }
    const auto body = server.server()->spawn(ground_walker_type(), client.client()->connection_id());
    server.world().get<sc::Transform>(body)->position = {16, floor.point.y + 0.5f, 24};
    g.advance(30);
    const auto mine = owned_body(client);
    if (!client.world().alive(mine)) { check(false, "client received its walker"); return; }
    auto& w = client.world();
    const auto source = w.create<st::StreamingSource, sc::Transform, sc::LocalToWorld>();
    w.get<st::StreamingSource>(source)->activate_radius = 4;
    w.get<st::StreamingSource>(source)->load_radius = 4;
    // the package's read stands still for so many frames, whatever the machine does beside them
    constexpr int kLate = 30;
    struct Reads {
        Reads() {
            st::Residency::fault_reads(st::Residency::ReadFault::Held);
            // a frame that waits for the read releases nothing itself: it gets the read late, and the checks below name the wait
            release = std::thread([this] {
                const jage::test::HangDeadline deadline(20.0);
                while (!over.load() && deadline.open()) p::sleep_ns(5'000'000);
                st::Residency::fault_reads(st::Residency::ReadFault::None);
            });
        }
        ~Reads() { over.store(true); release.join(); }
        std::atomic<bool> over{false};
        std::thread release;
    } const reads;
    int held = 0, below = 0, apart = 0, lost = 0;
    float first_x = 0, last_x = 0;
    jage::core::reset_frame_load_waits();
    std::uint64_t tick = 1;
    const jage::test::HangDeadline deadline(60.0);
    while (!g.client->activated(0) && deadline.open()) {
        {
            const jage::core::FrameThread on_frame("late ground test frame");
            g.client->update(w, tick);
            g.client->commit(w, tick);
        }
        if (++tick > kLate) st::Residency::fault_reads(st::Residency::ReadFault::None);
        client.client()->hold_prediction(!g.client->activated(0));
        auto* there = server.world().get<sc::Transform>(body);
        there->position.x += 0.01f;
        g.advance(1);
        p::sleep_ns(2'000'000);
        if (g.client->activated(0)) break;
        if (!w.alive(mine) || !client.client()->connection_id()) { ++lost; continue; }
        const auto at = w.get_read<sc::Transform>(mine)->position;
        if (held++ == 0) first_x = at.x;
        last_x = at.x;
        below += at.y < floor.point.y - 0.5f ? 1 : 0;
        apart += std::fabs(at.y - there->position.y) > 0.6f ? 1 : 0;
    }
    if (!g.client->activated(0))
        std::printf("    the chunk stayed out: state %d, %s, %u loads and %u activations pending, %u failed\n", static_cast<int>(g.client->state(0)), std::string(g.client->failure(0)).c_str(),
                    static_cast<unsigned>(g.client->pending_loads()), static_cast<unsigned>(g.client->counters().pending), static_cast<unsigned>(g.client->counters().failed));
    check(held >= kLate && lost == 0, "the session went on while the chunk was late");
    check(below == 0 && apart == 0, "the player stood where the server had it");
    check(last_x - first_x > 0.1f, "the server's snapshots moved it meanwhile");
    const auto waits = jage::core::frame_load_waits();
    check(waits.count == 0, waits.longest.empty() ? "no frame waited for the chunk" : waits.longest);
    g.mine = mine;
    client.client()->hold_prediction(false);
    g.advance(60);
    const auto& m = *w.get_read<ph::CharacterMotor>(mine);
    const auto end = w.get_read<sc::Transform>(mine)->position, there = server.world().get_read<sc::Transform>(body)->position;
    std::printf("    %d frames held, moved %.2f m by the server; then %d predicted steps, %.3f m from the server\n", held, static_cast<double>(last_x - first_x), g.running, static_cast<double>(std::hypot(end.x - there.x, end.y - there.y, end.z - there.z)));
    check(g.running > 0 && m.grounded, "prediction runs on the client's own ground");
    check(std::hypot(end.x - there.x, end.y - there.y, end.z - there.z) < 0.25f, "both ends agree");
}

JAGE_TEST(ground, a_promotion_reaches_both_present_and_future_client_blocks) {
    GroundPair g;
    if (!g.start()) { check(false, g.error); return; }
    auto& server = g.host->server();
    auto& client = g.host->client(0);
    g.activate(server, *g.server);
    const auto promote = [&](std::uint32_t chunk) {
        const auto* pkg = g.server->package(chunk);
        if (!pkg || pkg->statics.empty()) { check(false, "a static collider to promote"); return std::uint64_t{0}; }
        const auto stable = pkg->statics.front().stable;
        const auto e = g.server->promote(server.world(), chunk, stable, g.error);
        check(e.valid(), "promotion succeeded");
        if (e.valid()) server.world().destroy(e);
        return stable;
    };
    const auto early = promote(0);
    g.advance(90);
    g.activate(client, *g.client);
    check(g.client->promoted(0, early), "a new connection caught up before its first commit");
    const auto hit = [&](std::uint32_t chunk) {
        const auto* pkg = g.server->package(chunk);
        if (!pkg || pkg->statics.empty()) { check(false, "a static collider to query"); return std::uint64_t{0}; }
        const auto pos = st::record_world_position(*pkg, pkg->statics.front());
        ph::Hit h;
        check(ph::raycast(client.world(), {static_cast<float>(pos.x), static_cast<float>(pos.y) + 10, static_cast<float>(pos.z)}, {0, -1, 0}, 100, h), "terrain or original static under the ray");
        return h.stable_id;
    };
    check(hit(0) != early, "the first client commit excluded the promoted static");
    const auto original = hit(1);
    const auto late = promote(1);
    g.advance(30);
    check(original == late, "the client ray hit the original static");
    check(g.client->promoted(1, late) && hit(1) != late, "the resident block no longer collides with the removed static");
    check(g.client->refresh(client.world(), 1, 20, g.error) && hit(1) != late, "refresh keeps the exclusion");
}

JAGE_TEST(ground, a_local_promotion_on_the_client_leaves_the_servers_promotions_applied) {
    GroundPair g;
    if (!g.start()) { check(false, g.error); return; }
    auto& server = g.host->server();
    auto& client = g.host->client(0);
    g.activate(server, *g.server);
    g.advance(90);
    g.activate(client, *g.client);
    const auto* local = g.server->package(0);
    const auto* remote = g.server->package(1);
    if (!local || local->statics.empty() || !remote || remote->statics.empty()) { check(false, "static colliders to promote"); return; }
    const auto mine = g.client->promote(client.world(), 0, local->statics.front().stable, g.error);
    check(mine.valid(), "the client promoted a static of its own");
    const auto stable = remote->statics.front().stable;
    const auto e = g.server->promote(server.world(), 1, stable, g.error);
    check(e.valid(), "the server promoted a static");
    g.advance(30);
    std::printf("    client log %zu entries, server log %zu\n", g.client->promotions().size(), g.server->promotions().size());
    check(g.client->promoted(1, stable), "the server's promotion reached the client after its local one");
}

JAGE_TEST(ground, the_server_promotion_log_stops_at_the_limit_every_client_accepts) {
    check(st::ResidencyProfile::server().promotion_limit == st::kMaxStaticPromotions && st::ResidencyProfile::client().promotion_limit == st::kMaxStaticPromotions,
          "both profiles default to the shared limit");
    GroundPair g;
    g.server_limit = 1;
    if (!g.start()) { check(false, g.error); return; }
    auto& server = g.host->server();
    g.activate(server, *g.server);
    const auto* first = g.server->package(0);
    const auto* second = g.server->package(1);
    if (!first || first->statics.empty() || !second || second->statics.empty()) { check(false, "static colliders to promote"); return; }
    check(g.server->promote(server.world(), 0, first->statics.front().stable, g.error).valid(), "the first promotion fits");
    g.error.clear();
    check(!g.server->promote(server.world(), 1, second->statics.front().stable, g.error).valid() && !g.error.empty(), "a promotion past the limit is refused");
    check(g.server->promotions().size() == 1 && !g.server->promoted(1, second->statics.front().stable), "the refused record stays static");
    g.advance(30);
    check(g.client->promotions().size() == 1, "the client followed the bounded log");
    std::vector<st::StaticPromotion> full(st::kMaxStaticPromotions);
    for (std::size_t i = 0; i < full.size(); ++i) full[i] = {2, i + 1};
    std::string error;
    check(g.client->follow_promotions(full, true, error), "a client follows a log of the full limit");
    const st::StaticPromotion past{2, full.size() + 1};
    check(!g.client->follow_promotions(std::span(&past, 1), false, error), "a client refuses an entry past the limit");
}
