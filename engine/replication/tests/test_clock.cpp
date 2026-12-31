#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/net/simulator.hpp"
#include "jage/net/token.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

using namespace jage::replication;
namespace ecs = jage::ecs;
namespace net = jage::net;
namespace core = jage::core;
namespace scene = jage::scene;
namespace schema = jage::schema;
using jage::test::check;

struct ClockNote {
    std::uint32_t n = 0;
};
JAGE_SCHEMA_TRAITS(ClockNote);
JAGE_EVENT_IMPL(ClockNote, 1) {
    b.internal();
    b.route(schema::EventRoute::ServerToClients);
    JAGE_FIELD(n);
}

namespace {

constexpr std::int64_t kServerFrame = 1'000'000'000 / 60;
constexpr double kTick = 1000.0 / 30;  // ms
constexpr std::uint64_t kCrate = core::fnv1a64("clock.crate") & ~(1ull << 63);

struct Frame {
    double ms = 0, length = 0;  // since the first snapshot, and the frame's own
    std::uint64_t steps = 0;
    std::uint32_t current = 0, newest = 0;
    double lead = 0, slack = 0, interp = 0, timeline = 0, rtt = 0;
    std::uint64_t late = 0, missing = 0, neutral = 0, corrections = 0, skipped = 0, unchecked = 0;
};

NetTime net_time(ecs::World& w) {
    NetTime t{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = v.get_read<NetTime>()[0]; });
    return t;
}

// A server and one client of the sea over the loopback hub on a stepped clock: the server pumps every 16.7 ms, the client when a test says.
struct ClockRig {
    std::int64_t now = 0, next_server = 0, last_client = 0, first = -1, server_frame = kServerFrame;
    LocalHost host;
    std::uint64_t steps_before = 0;
    float turn = 0.3f;
    bool steer = true, server_stands = false;

    static LocalHostOptions options(std::int64_t& now, std::uint32_t send_hz, bool crate) {
        LocalHostOptions o;
        o.clients = 1;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.server.send_hz = send_hz;
        o.setup = [crate](Session& s) {
            SeaRules rules;
            rules.npcs = 2;
            rules.push_every = 0;
            install_sea(s, rules);
            if (!crate) return;
            const ecs::Entity e = s.world().create<scene::Transform>();
            GhostConfig c;
            c.name = "clock.crate";
            c.mode = NetGhostMode::Predicted;
            if (ServerReplication* r = s.server()) (void)r->register_prefab(e, c);
            if (ClientReplication* r = s.client()) (void)r->register_prefab(e, c);
        };
        return o;
    }
    explicit ClockRig(double latency_ms, std::uint32_t send_hz = 30, bool crate = false) : host(options(now, send_hz, crate)) {
        net::SimProfile link;
        link.latency_ms = latency_ms;
        (void)host.set_profile(0, link, link);
    }
    Session& client() { return host.client(0); }
    ClientReplication& repl() { return *client().client(); }
    const ServerStats& server_stats() { return host.server().server()->stats(); }
    // The server's frames until `until`, the client standing.
    void wait_until(std::int64_t until) {
        for (; next_server <= until; next_server += server_frame)
            if (!server_stands) host.update_server(now = next_server);
        now = until;
    }
    // One client frame `length_ms` after the last, the helm held at `turn` while `steer`.
    Frame frame(double length_ms) {
        wait_until(last_client + static_cast<std::int64_t>(length_ms * 1e6));
        ecs::World& cw = client().world();
        const ecs::Entity conn = repl().connection();
        if (steer && cw.alive(conn))
            if (const NetCommandTarget* t = cw.get_read<NetCommandTarget>(conn); t != nullptr && t->target.id != 0)
                if (SeaHelm* h = cw.get<SeaHelm>(ecs::Entity::from_id(t->target.id))) {
                    h->turn = turn;
                    h->throttle = 1;
                }
        Frame f;
        f.length = static_cast<double>(now - last_client) / 1e6;
        last_client = now;
        client().update(now);
        f.steps = client().simulation().stats().steps - steps_before;
        steps_before = client().simulation().stats().steps;
        const ClientStats& st = repl().stats();
        if (first < 0 && st.snapshots > 0) first = now;
        f.ms = first < 0 ? 0 : static_cast<double>(now - first) / 1e6;
        const NetTime time = net_time(cw);
        f.current = repl().predicted_tick().value - 1;
        f.newest = time.confirmed_tick.value;
        f.interp = time.interpolation_tick.value == 0 ? 0 : static_cast<double>(time.interpolation_tick.value) - 1 + static_cast<double>(time.interpolation_fraction);
        f.timeline = st.interpolation_timeline;
        f.lead = st.lead_ticks;
        f.slack = st.command_slack;
        f.rtt = st.rtt_ms;
        f.corrections = st.corrections;
        f.skipped = st.skipped_ticks;
        f.unchecked = st.reconcile_skipped;
        const ServerStats& ss = server_stats();
        f.late = ss.inputs_late;
        f.missing = ss.inputs_missing;
        f.neutral = ss.inputs_neutral;
        return f;
    }
    // Frames of 16.7 ms until the first snapshot, then `settle_s` seconds more.
    void join(double settle_s) {
        while (first < 0) {
            (void)frame(1000.0 / 60);
            check(now < jage::test::kNetworkBudgetNs, "the client joins within the network budget");
            if (now >= jage::test::kNetworkBudgetNs) return;
        }
        run(settle_s, 1000.0 / 60);
    }
    std::vector<Frame> run(double seconds, double length_ms) {
        std::vector<Frame> out;
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) out.push_back(frame(length_ms));
        return out;
    }
};

struct Summary {
    std::size_t not_ahead = 0, slack_negative_until = 0, stood = 0;  // stood: the most frames in a row without a step
    double lead_min = 1e9, lead_max = -1e9, interp_back = 0, interp_jump = 0;
};
// The frames from `from` on: the clock against the newest snapshot, the slack, the lead, the step gaps in tick periods and the timeline.
Summary summarise(const std::vector<Frame>& f, std::size_t from = 0) {
    Summary s;
    double last_interp = -1;
    std::size_t run = 0;
    for (std::size_t i = from; i < f.size(); ++i) {
        if (f[i].newest != 0 && f[i].current <= f[i].newest) ++s.not_ahead;
        if (f[i].slack < 0) s.slack_negative_until = i - from + 1;
        s.lead_min = std::min(s.lead_min, f[i].lead);
        s.lead_max = std::max(s.lead_max, f[i].lead);
        run = f[i].steps > 0 ? 0 : run + 1;
        s.stood = std::max(s.stood, run);
        if (f[i].interp > 0 && last_interp > 0) {
            s.interp_back = std::max(s.interp_back, last_interp - f[i].interp);
            s.interp_jump = std::max(s.interp_jump, f[i].interp - last_interp - f[i].length / kTick);
        }
        if (f[i].interp > 0) last_interp = f[i].interp;
    }
    return s;
}

void print(const char* what, const std::vector<Frame>& f, const Summary& s) {
    const Frame& a = f.front();
    const Frame& b = f.back();
    std::printf("  %s: %zu frames, %zu not ahead, slack below 0 until frame %zu, lead %.2f to %.2f, at most %zu frames in a row without a step, timeline back %.3f jump %.3f; "
                "server inputs late %llu missing %llu neutral %llu; %llu ticks skipped, %llu corrections, %llu unchecked\n",
                what, f.size(), s.not_ahead, s.slack_negative_until, s.lead_min, s.lead_max, s.stood, s.interp_back, s.interp_jump,
                static_cast<unsigned long long>(b.late - a.late), static_cast<unsigned long long>(b.missing - a.missing), static_cast<unsigned long long>(b.neutral - a.neutral),
                static_cast<unsigned long long>(b.skipped - a.skipped), static_cast<unsigned long long>(b.corrections - a.corrections),
                static_cast<unsigned long long>(b.unchecked - a.unchecked));
}

}  // namespace

// The client's first poll comes 300 ms after the server began to send, a batch of snapshots waiting: ahead from its first step, at 30 and 10 Hz.
JAGE_TEST(clock, a_client_whose_first_poll_comes_late_is_ahead_from_its_first_snapshot) {
    for (const std::uint32_t send_hz : {30u, 10u}) {
        ClockRig rig(50, send_hz);
        while (rig.server_stats().snapshots == 0 && rig.now < jage::test::kNetworkBudgetNs) (void)rig.frame(1000.0 / 60);
        rig.wait_until(rig.now + 300'000'000);
        std::vector<Frame> f;
        while (rig.first < 0 && rig.now < jage::test::kNetworkBudgetNs) f.push_back(rig.frame(1000.0 / 60));
        const std::vector<Frame> after = rig.run(2.0, 1000.0 / 60);
        f.insert(f.end(), after.begin(), after.end());
        std::size_t at = 0;
        while (at < f.size() && f[at].newest == 0) ++at;
        const Summary s = summarise(f, at);
        std::printf("  send rate %u Hz\n", send_hz);
        print("first poll 300 ms late", std::vector<Frame>(f.begin() + static_cast<std::ptrdiff_t>(at), f.end()), s);
        check(s.not_ahead == 0, "the clock is ahead of the newest snapshot from the first step on");
        check(f.back().unchecked == 0, "no new state of a predicted ghost goes unchecked");
    }
}

// Frames of 150 ms, beyond the cap of 4 steps: the clock skips the oldest owed ticks and stays ahead, the lead off both clamps.
JAGE_TEST(clock, frames_of_150_ms_keep_the_clock_ahead_of_every_snapshot) {
    ClockRig rig(50);
    rig.join(1.0);
    const std::vector<Frame> f = rig.run(3.0, 150);
    const Summary s = summarise(f, 1);
    print("170 ms frames", f, s);
    check(s.not_ahead == 0, "ahead in every frame");
    check(f.back().skipped > f.front().skipped, "the frames skipped owed ticks");
    check(f.back().late == f[1].late, "no input arrives late");
    check(f.back().neutral == f.front().neutral, "no tick takes a neutral input");
    check(s.lead_min > 0.5 && s.lead_max < 32, "the lead stays off both clamps");
    check(f.back().unchecked == f.front().unchecked, "every new state is checked");
}

// A held helm under frames of 200 ms: the server repeats it for the skipped ticks and never takes the neutral input.
JAGE_TEST(clock, frames_of_200_ms_never_give_a_held_input_a_neutral_tick) {
    ClockRig rig(50);
    rig.join(1.0);
    const std::vector<Frame> f = rig.run(3.0, 200);
    const Summary s = summarise(f, 1);
    print("200 ms frames, the helm held", f, s);
    check(f.back().neutral == f.front().neutral, "no neutral input");
    check(f.back().late == f[1].late, "no input arrives late");
    check(s.not_ahead == 0, "ahead in every frame");
}

// A 300 ms hitch in the frame after the first snapshot, then normal frames: slack, lead and the remote ghosts' timeline hold.
JAGE_TEST(clock, a_hitch_after_the_first_snapshot_keeps_slack_lead_and_timeline) {
    ClockRig rig(50);
    std::vector<Frame> f;
    while (rig.first < 0 && rig.now < jage::test::kNetworkBudgetNs) f.push_back(rig.frame(1000.0 / 60));
    const double before = rig.repl().stats().lead_ticks;
    f.push_back(rig.frame(300));
    const std::vector<Frame> after = rig.run(3.0, 1000.0 / 60);
    const Summary s = summarise(after);
    print("hitch at the first snapshot", after, s);
    check(f.back().skipped > 0, "the hitch's frame skipped the oldest owed ticks");
    check(s.not_ahead == 0, "ahead in every frame after it");
    check(s.slack_negative_until <= 5, "the slack is at 0 or above from the fifth frame after the hitch");
    check(after.back().late == after[std::min<std::size_t>(5, after.size() - 1)].late, "no input arrives late after it");
    check(s.lead_max - before <= 1 && before - s.lead_min <= 1, "the lead stays within 1 tick of its value before");
    // the jitter buffer folds the snapshots that waited through the hitch: a frame's advance beyond its length, 1.08 ticks before the skip rule too
    check(s.interp_back == 0 && s.interp_jump < 1.5, "the remote ghosts' timeline never steps back and moves on by the frame's length, not the clock's jump");
}

// The server stands for half a second under a client at 60 frames a second and then sends on, every snapshot later than the client's estimate.
JAGE_TEST(clock, a_server_that_stood_holds_the_remote_timeline_and_never_steps_it_back) {
    ClockRig rig(50, 60);
    rig.join(2.0);
    rig.server_stands = true;
    std::vector<Frame> f = rig.run(0.5, 1000.0 / 60);
    rig.server_stands = false;
    const std::size_t resumed = f.size();
    const std::vector<Frame> after = rig.run(3.0, 1000.0 / 60);
    f.insert(f.end(), after.begin(), after.end());
    const Summary s = summarise(f);
    std::size_t stood = 0, run = 0;
    double timeline_back = 0;
    for (std::size_t i = 1; i < f.size(); ++i)
        if (f[i].timeline < f[i - 1].timeline) timeline_back = std::max(timeline_back, f[i - 1].timeline - f[i].timeline);
    for (std::size_t i = resumed; i < f.size(); ++i) {
        run = f[i].timeline == f[i - 1].timeline ? run + 1 : 0;
        stood = std::max(stood, run);
    }
    const double behind = static_cast<double>(f.back().newest) - f.back().interp;
    std::printf("  a server that stood 500 ms: timeline back %.3f (view back %.3f) ticks at most, stood %zu frames in a row after the server went on, then %.2f ticks behind the newest snapshot\n",
                timeline_back, s.interp_back, stood, behind);
    check(f[resumed - 1].timeline > static_cast<double>(f[resumed - 1].newest) + 10, "the timeline ran on past the newest snapshot while the server stood");
    check(f[resumed - 1].interp == static_cast<double>(f[resumed - 1].newest), "the published view held at the newest snapshot while the server stood");
    JAGE_CHECK(timeline_back == 0 && s.interp_back == 0);
    check(stood >= 8 && stood < 60, "the timeline stood until the estimate passed it, for less than a second");
    check(behind >= 2 && behind <= 6, "then it runs its delay behind the newest snapshot again");
}

// The server restores an earlier step under a joined client, 60 ticks back and 18060 (ten minutes at 30 Hz): the client takes the
// new timeline, its confirmed and interpolation ticks follow the restored ticks, a remote ghost interpolates, its acknowledgements count.
JAGE_TEST(clock, a_client_follows_its_servers_restore_to_an_earlier_step) {
    for (const std::uint64_t ahead : {std::uint64_t{0}, std::uint64_t{18000}}) {
        ClockRig rig(50, 30);
        rig.join(1.0);
        jage::sim::Simulation& sim = rig.host.server().simulation();
        ServerReplication& server = *rig.host.server().server();
        const jage::sim::TimeState earlier = sim.state();
        std::string error;
        if (ahead != 0) {
            jage::sim::TimeState later = earlier;
            later.step += ahead;
            check(sim.restore(later, error), "the server jumps ahead");
        }
        (void)rig.run(1.0, 1000.0 / 60);
        ecs::Entity npc{};
        ecs::Query npcs(rig.host.server().world(), ecs::QueryDesc{{ecs::type_id<SeaNpc>()}, {}, {}, {}, false});
        npcs.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && npc == ecs::Entity{}) npc = v.entities()[0]; });
        const std::int32_t id = server.ghost_info(npc).id;
        ecs::World& cw = rig.client().world();
        ecs::Entity drawn{};
        ecs::Query ghosts(cw, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {}, {}, {}, false});
        ghosts.each_chunk([&](ecs::ChunkView& v) {
            const auto g = v.get_read<NetGhost>();
            for (std::size_t i = 0; i < v.count; ++i)
                if (g[i].id == id) drawn = v.entities()[i];
        });
        const auto position = [&] { return cw.alive(drawn) ? cw.get_read<scene::Transform>(drawn)->position : schema::Vec3{}; };
        const auto same = [](const schema::Vec3& a, const schema::Vec3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
        Frame last{};
        std::size_t still_before = 0;
        schema::Vec3 was = position();
        for (int i = 0; i < 60; ++i) {
            last = rig.frame(1000.0 / 60);
            still_before += last.steps > 0 && same(position(), was) ? 1 : 0;
            was = position();
        }
        const std::uint32_t from = server.tick().value;
        check(sim.restore(earlier, error), "the server restores the earlier step");
        const std::uint32_t to = static_cast<std::uint32_t>(earlier.step) + 1;
        std::vector<Frame> f;
        std::vector<schema::Vec3> at;
        for (int i = 0; i < 180; ++i) {
            f.push_back(rig.frame(1000.0 / 60));
            at.push_back(position());
        }
        std::size_t confirmed_at = f.size(), shown_at = f.size(), stood = 0, run = 0, still = 0;
        double back = 0;
        for (std::size_t i = 0; i < f.size(); ++i) {
            if (confirmed_at == f.size() && f[i].newest != 0 && f[i].newest < last.newest) confirmed_at = i;
            if (shown_at == f.size() && f[i].interp > 0 && f[i].interp < last.interp) shown_at = i;
            if (shown_at == f.size() || i <= shown_at) continue;
            back = std::max(back, f[i - 1].interp - f[i].interp);
            run = f[i].interp == f[i - 1].interp ? run + 1 : 0;
            stood = std::max(stood, run);
            if (i > shown_at + 6 && f[i].steps > 0 && same(at[i], at[i - 1])) ++still;
        }
        const double behind = static_cast<double>(f.back().newest) - f.back().interp;
        const GhostInfo info = server.ghost_info(npc);
        const NetTick acked = info.connections.empty() ? NetTick{} : info.connections[0].acked_tick;
        std::printf("  restored from tick %u to %u: confirmed tick on the new timeline after %zu frames, interpolation tick after %zu; then back %.3f ticks at most, "
                    "stood %zu frames in a row, %.2f ticks behind the newest snapshot; the remote ghost still in %zu steps (%zu in the 60 frames before); the server's acknowledged tick %u at %u\n",
                    from, to, confirmed_at, shown_at, back, stood, behind, still, still_before, acked.value, server.tick().value);
        check(from >= to + 59 + static_cast<std::uint32_t>(ahead), "the server went back by the restore distance");
        check(confirmed_at <= 9, "the confirmed tick takes the restored ticks within the round trip's half, a send period and a frame");
        check(shown_at <= confirmed_at + 9, "the interpolation tick follows within the delay");
        check(back == 0 && stood <= 1, "on the new timeline the interpolation never steps back and moves every frame");
        check(behind >= 1 && behind <= 6, "it runs its delay behind the newest snapshot");
        check(still == 0 && still_before == 0, "the remote ghost moves in every step, before the restore and on the new timeline");
        check(acked.valid() && !acked.newer_than(server.tick()) && acked.newer_than(NetTick{to}), "the client's acknowledgements of the new timeline reach the server");
    }
}

// What the client's Predicted group runs under names the same tick, step and time in the first run and in every replay
JAGE_TEST(clock, a_replayed_tick_has_the_servers_step_and_time) {
    ClockRig rig(50, 30);
    jage::sim::Simulation& server = rig.host.server().simulation();
    std::string error;
    jage::sim::TimeState days = server.state();
    days.step = 77'760'000;  // thirty days at 30 Hz
    check(server.restore(days, error), "the server has run for thirty days: " + error);
    struct Seen {
        std::uint64_t first = 0, again = 0, wrong = 0, wrong_time = 0;
    } seen;
    jage::sim::System s;
    s.name = "clock.names";
    s.group = jage::sim::Group::Predicted;
    s.order = 1000;
    s.user = &seen;
    s.main = [](ecs::World& w, const jage::sim::Tick& tick, void* user) {
        Seen& n = *static_cast<Seen*>(user);
        const NetTime t = net_time(w);
        if (!t.server_tick.valid()) return;
        ++(t.resimulating != 0 ? n.again : n.first);
        n.wrong += tick.step != t.server_tick.value ? 1 : 0;
        n.wrong_time += std::fabs(tick.elapsed - static_cast<double>(t.server_tick.value) / 30) > 1e-6 ? 1 : 0;
    };
    check(rig.client().simulation().add(std::move(s)) != jage::sim::kNoSystem, "the system attaches");
    rig.join(1.0);
    // the server turns the ship aside: the client corrects and replays
    ecs::Query ships(rig.host.server().world(), ecs::QueryDesc{{ecs::type_id<SeaShip>()}, {}, {}, {}, false});
    for (int push = 0; push < 5; ++push) {
        ships.each_chunk([&](ecs::ChunkView& v) { for (SeaShip& ship : v.get<SeaShip>()) ship.heading += 20; });
        (void)rig.run(0.5, 1000.0 / 60);
    }
    std::printf("  %llu first runs and %llu replayed ticks after %llu corrections: %llu under another step than their tick, %llu at another time\n", static_cast<unsigned long long>(seen.first),
                static_cast<unsigned long long>(seen.again), static_cast<unsigned long long>(rig.repl().stats().corrections), static_cast<unsigned long long>(seen.wrong), static_cast<unsigned long long>(seen.wrong_time));
    check(seen.first > 60 && seen.again > 5, "ticks run and run again");
    check(seen.wrong == 0, "a tick's step is the server's");
    check(seen.wrong_time == 0, "and its time is the server's");
}

// A server whose input history of the client's ship is full (128 ticks) restores a step 18059 ticks back: the new timeline's
// inputs, which vary every tick, are applied from the first seconds on, none of its ticks takes the neutral input.
JAGE_TEST(clock, a_restore_far_back_applies_the_new_timelines_inputs_over_a_full_history) {
    ClockRig rig(50, 30);
    rig.join(1.0);
    jage::sim::Simulation& sim = rig.host.server().simulation();
    const jage::sim::TimeState earlier = sim.state();
    jage::sim::TimeState later = earlier;
    later.step += 18000;
    std::string error;
    check(sim.restore(later, error), "the server jumps ahead");
    (void)rig.run(5.0, 1000.0 / 60);
    ecs::World& sw = rig.host.server().world();
    ecs::Entity ship{};
    ecs::Query ships(sw, ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<SeaHelm>()}, {}, {}, {}, false});
    ships.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && ship == ecs::Entity{}) ship = v.entities()[0]; });
    const auto window = [&](std::uint64_t& neutral, std::uint64_t& applied, std::size_t& turns) {
        const ServerStats& ss = rig.server_stats();
        const std::uint64_t n0 = ss.inputs_neutral, a0 = ss.inputs_applied;
        std::vector<float> seen;
        for (int i = 0; i < 120; ++i) {
            (void)rig.frame(1000.0 / 60);
            const float turn = sw.alive(ship) ? sw.get_read<SeaHelm>(ship)->turn : 0.0f;
            if (std::find(seen.begin(), seen.end(), turn) == seen.end()) seen.push_back(turn);
        }
        neutral = ss.inputs_neutral - n0;
        applied = ss.inputs_applied - a0;
        turns = seen.size();
    };
    std::uint64_t neutral_before = 0, applied_before = 0, neutral = 0, applied = 0;
    std::size_t turns_before = 0, turns = 0;
    window(neutral_before, applied_before, turns_before);
    check(sim.restore(earlier, error), "the server restores the earlier step");
    (void)rig.run(0.5, 1000.0 / 60);
    window(neutral, applied, turns);
    std::printf("  2 s before the restore: %llu inputs applied, %llu neutral, %zu helm values; 2 s from 0.5 s after it: %llu applied, %llu neutral, %zu helm values\n",
                static_cast<unsigned long long>(applied_before), static_cast<unsigned long long>(neutral_before), turns_before, static_cast<unsigned long long>(applied),
                static_cast<unsigned long long>(neutral), turns);
    check(neutral_before == 0 && applied_before >= 55 && turns_before >= 30, "before the restore every tick applies the client's varying input");
    check(neutral == 0 && applied >= 55, "on the new timeline every tick applies an input, none the neutral one");
    check(turns >= 30, "the applied helm follows the client's varying input");
}

// The same hitch in play, 2 s after the join.
JAGE_TEST(clock, a_hitch_in_play_keeps_slack_lead_and_timeline) {
    ClockRig rig(50);
    rig.join(2.0);
    const double before = rig.repl().stats().lead_ticks;
    const Frame hitch = rig.frame(300);
    const std::vector<Frame> after = rig.run(3.0, 1000.0 / 60);
    const Summary s = summarise(after);
    print("hitch in play", after, s);
    check(hitch.skipped > 0, "the hitch's frame skipped the oldest owed ticks");
    check(s.not_ahead == 0, "ahead in every frame after it");
    check(s.slack_negative_until <= 5, "the slack is at 0 or above from the fifth frame after the hitch");
    check(after.back().late == after[std::min<std::size_t>(5, after.size() - 1)].late, "no input arrives late after it");
    check(s.lead_max - before <= 0.5 && before - s.lead_min <= 0.5, "the lead stays within half a tick of its value before");
    // the jitter buffer folds the snapshots that waited through the hitch: a frame's advance beyond its length, 1.08 ticks before the skip rule too
    check(s.interp_back == 0 && s.interp_jump < 1.5, "the remote ghosts' timeline never steps back and moves on by the frame's length, not the clock's jump");
}

// The client's packets lost for 300 ms on the way up: it skips no tick, so neither of its holds acts. The server leaves the gap out of the
// slack, so slack and lead stay within half a tick of their values before, also where 3 ms of jitter move the one reading after the gap.
JAGE_TEST(clock, commands_lost_for_300_ms_leave_slack_and_lead) {
    for (const auto& [frame_ms, jitter_ms] : {std::pair{1000.0 / 30, 0.0}, {1000.0 / 60, 0.0}, {1000.0 / 30, 3.0}, {1000.0 / 60, 3.0}}) {
        ClockRig rig(50);
        net::SimProfile up, down;
        up.latency_ms = down.latency_ms = 50;
        up.jitter_ms = down.jitter_ms = jitter_ms;
        (void)rig.host.set_profile(0, up, down);
        rig.join(0.5);
        const Frame before = rig.run(4.0, frame_ms).back();
        up.loss = 1;
        (void)rig.host.set_profile(0, up, down);
        std::vector<Frame> f = rig.run(0.3, frame_ms);
        up.loss = 0;
        (void)rig.host.set_profile(0, up, down);
        const std::vector<Frame> after = rig.run(3.0, frame_ms);
        f.insert(f.end(), after.begin(), after.end());
        const Summary s = summarise(f);
        double slack_min = 1e9;
        for (const Frame& x : f) slack_min = std::min(slack_min, x.slack);
        print(frame_ms > 20 ? "commands lost for 300 ms, 33.3 ms frames" : "commands lost for 300 ms, 16.7 ms frames", f, s);
        std::printf("  jitter %.0f ms, slack %.2f before, %.2f at least after; lead %.2f before\n", jitter_ms, before.slack, slack_min, before.lead);
        check(f.back().missing > before.missing, "the server missed inputs in the gap");
        check(f.back().skipped == before.skipped, "the client skipped no tick");
        check(slack_min >= before.slack - 0.5, "the slack stays within half a tick of its value before");
        check(s.lead_max - before.lead <= 0.5 && before.lead - s.lead_min <= 0.5, "so does the lead");
    }
}

// Bug: with one frame of commands between two such gaps the second gap's margin became the slack itself, -4. It folds by a fifth, as the
// manual says of gaps in a row.
JAGE_TEST(clock, a_second_gap_after_one_frame_of_commands_folds_into_the_slack) {
    for (const double frame_ms : {1000.0 / 30, 1000.0 / 60}) {
        ClockRig rig(50);
        rig.join(0.5);
        const Frame before = rig.run(4.0, frame_ms).back();
        net::SimProfile up, down;
        up.latency_ms = down.latency_ms = 50;
        double slack_min = 1e9;
        for (const auto& [loss, seconds] : {std::pair{1.0, 0.3}, {0.0, 0.033}, {1.0, 0.3}, {0.0, 3.0}}) {
            up.loss = loss;
            (void)rig.host.set_profile(0, up, down);
            for (const Frame& x : rig.run(seconds, frame_ms)) slack_min = std::min(slack_min, x.slack);
        }
        std::printf("  two gaps of 300 ms, %.1f ms frames: slack %.2f before, %.2f at least after\n", frame_ms, before.slack, slack_min);
        check(slack_min >= before.slack - 1.5, "the second gap takes a fifth of its margin off the slack");
    }
}

// Bug: the second command of a bunch cleared the mark its gap had set, so every bunch counted as a lone gap and the lead stood while ticks ran
// without their input. The packets of one window arrive together at its end.
JAGE_TEST(clock, commands_that_begin_to_come_in_bunches_raise_the_lead) {
    for (const double bunch_ms : {200.0, 300.0}) {
        ClockRig rig(50);
        rig.join(0.5);
        const Frame before = rig.run(4.0, 1000.0 / 60).back();
        const std::int64_t from = rig.now, window = static_cast<std::int64_t>(bunch_ms * 1e6);
        net::SimProfile up, down;
        down.latency_ms = 50;
        std::vector<Frame> f;
        while (rig.now - from < 10'000'000'000) {
            const std::int64_t at = rig.last_client + kServerFrame - from;
            up.latency_ms = 50 + static_cast<double>(window - 1 - at % window) / 1e6;
            (void)rig.host.set_profile(0, up, down);
            f.push_back(rig.frame(1000.0 / 60));
        }
        const Frame& early = f[59];
        const Frame& settled = f[f.size() - 121];
        const Frame& end = f.back();
        std::printf("  bunches of %.0f ms: lead %.2f before, %.2f at the end, slack %.2f; inputs missing %llu in the first second, %llu in the last two; neutral %llu there\n",
                    bunch_ms, before.lead, end.lead, end.slack, static_cast<unsigned long long>(early.missing - before.missing),
                    static_cast<unsigned long long>(end.missing - settled.missing), static_cast<unsigned long long>(end.neutral - settled.neutral));
        check(early.missing - before.missing >= 8, "the first bunches leave ticks without their input");
        check(end.lead >= before.lead + 3, "the lead rises by the wait the bunches need");
        check(end.missing - settled.missing <= 2 && end.neutral == settled.neutral, "then every tick has its input");
    }
}

// A server that draws five frames a second, six ticks each, from the join on: every packet of its frame arrives in the first of them.
JAGE_TEST(clock, a_server_that_steps_six_ticks_a_frame_settles_the_lead) {
    ClockRig rig(50);
    rig.server_frame = 200'000'000;
    rig.join(7.0);
    const Frame before = rig.frame(1000.0 / 60);
    const std::vector<Frame> f = rig.run(4.0, 1000.0 / 60);
    const Summary s = summarise(f);
    print("six ticks a server frame", f, s);
    check(s.lead_max - s.lead_min <= 0.5 && s.lead_max <= 6, "the lead stands, it does not run on");
    check(f.back().slack >= 1 && f.back().slack <= 3, "at the slack it aims for");
    check(f.back().missing == before.missing && f.back().neutral == before.neutral, "and every tick has its input");
}

// A hitch of 900 ms in play: its own round-trip samples arrive in the frame that skips, after that frame's count, so the clock keeps
// the round trip from before it and its steps stay as far ahead of the server as before.
JAGE_TEST(clock, a_hitch_whose_samples_arrive_in_its_skipping_frame_keeps_the_round_trip_before_it) {
    ClockRig rig(50);
    rig.join(2.0);
    auto ahead = [&](const Frame& f) { return static_cast<std::int64_t>(f.current) - static_cast<std::int64_t>(rig.host.server().server()->tick().value); };
    std::int64_t before = -1000, after = -1000;
    for (int i = 0; i < 30; ++i) before = std::max(before, ahead(rig.frame(1000.0 / 60)));
    const double rtt = rig.repl().stats().rtt_ms;
    const Frame hitch = rig.frame(900);
    const std::int64_t at_hitch = ahead(hitch);
    for (int i = 0; i < 60; ++i) after = std::max(after, ahead(rig.frame(1000.0 / 60)));
    std::printf("  hitch of 900 ms: round trip %.1f ms before, %.1f ms after its frame; ticks ahead of the server at most %lld before, %lld in it, "
                "%lld in the second after\n", rtt, hitch.rtt, static_cast<long long>(before), static_cast<long long>(at_hitch), static_cast<long long>(after));
    check(hitch.skipped > 0 && hitch.rtt > rtt + 50, "the frame skips and the hitch's own samples arrive in it");
    check(at_hitch <= before && after <= before + 1, "the steps stay as far ahead of the server as before");
}

// After a hitch, frames of 100 ms (3 ticks, under the cap): the lead grows by what a packet a frame needs and stays off its floor.
JAGE_TEST(clock, frames_of_100_ms_after_a_hitch_hold_the_lead_off_its_floor) {
    ClockRig rig(50);
    rig.join(1.0);
    (void)rig.frame(300);
    const std::vector<Frame> f = rig.run(3.0, 100);
    const Summary s = summarise(f);
    print("hitch, then 100 ms frames", f, s);
    check(s.lead_min > 1, "the lead stays off its floor of 0.5");
    check(f.back().neutral == f.front().neutral, "no neutral input");
    check(s.not_ahead == 0, "ahead in every frame");
}

// One packet a tick (frames of 16.7 ms at 30 Hz): the slack the server takes at each tick reads as the one at arrival did.
JAGE_TEST(clock, one_packet_a_tick_holds_the_lead_at_its_target) {
    ClockRig rig(50);
    rig.join(2.0);
    const std::vector<Frame> f = rig.run(4.0, 1000.0 / 60);
    const Summary s = summarise(f);
    print("steady", f, s);
    check(std::fabs(f.back().lead - 2) <= 1, "the lead stands within 1 tick of target_command_slack");
    check(f.back().slack >= 1, "the slack holds");
    check(f.back().late == f.front().late && f.back().missing == f.front().missing, "every input on time");
}

// A command packet lost at frames of 150 ms: a held helm loses the ticks past neutral_after to the neutral input; a changing helm costs at
// most one correction more than the held one, whose skipped ticks are corrected as well.
JAGE_TEST(clock, a_lost_command_packet_under_frames_of_150_ms) {
    std::uint64_t held_corrections = 0;
    for (const bool changing : {false, true}) {
        ClockRig rig(50);
        rig.join(1.0);
        (void)rig.run(1.0, 150);
        const Frame before = rig.frame(170);
        net::SimProfile link, lost;
        link.latency_ms = lost.latency_ms = 50;
        lost.loss = 1;
        if (changing) rig.turn = -0.3f;
        (void)rig.host.set_profile(0, lost, link);
        (void)rig.frame(170);
        (void)rig.host.set_profile(0, link, link);
        const std::vector<Frame> after = rig.run(1.5, 150);
        const Summary s = summarise(after);
        print(changing ? "a lost packet, the helm changed in it" : "a lost packet, the helm held", after, s);
        const std::uint64_t neutral = after.back().neutral - before.neutral, corrections = after.back().corrections - before.corrections;
        std::printf("  %s: %llu neutral ticks, %llu corrections\n", changing ? "changing" : "held", static_cast<unsigned long long>(neutral), static_cast<unsigned long long>(corrections));
        if (!changing) {
            held_corrections = corrections;
            // the lost frame's 4 ticks and a skipped one each side, 6, less neutral_after 4: the loss shows only after those ticks passed
            check(neutral <= 2, "a held helm takes the neutral input on at most two ticks");
        } else {
            check(corrections <= held_corrections + 1, "the changed helm costs at most one correction more than the held one");
        }
        check(std::fabs(after.back().lead - before.lead) <= 1, "the lead stays within 1 tick");
    }
}

// A second predicted ghost at rest across a hitch whose ticks were skipped: the replay starts in the gap and it does not move.
JAGE_TEST(clock, a_predicted_ghost_at_rest_does_not_move_across_skipped_ticks) {
    ClockRig rig(50, 30, true);
    const ecs::Entity crate = rig.host.server().server()->spawn(kCrate);
    rig.host.server().world().get<scene::Transform>(crate)->position = schema::Vec3{12, 0, 7};
    rig.join(1.0);
    ClientReplication& c = rig.repl();
    const ecs::Entity mine = c.ghost_entity(rig.host.server().server()->ghost_info(crate).id);
    check(rig.client().world().alive(mine), "the client holds the crate");
    if (!rig.client().world().alive(mine)) return;
    const schema::Vec3 at = rig.client().world().get_read<scene::Transform>(mine)->position;
    const std::uint64_t corrections = c.stats().corrections;
    rig.turn = -0.3f;  // the own ship's correction after the hitch replays from inside the skipped ticks
    const Frame hitch = rig.frame(300);
    double moved = 0;
    for (int i = 0; i < 60; ++i) {
        (void)rig.frame(1000.0 / 60);
        const schema::Vec3 p = rig.client().world().get_read<scene::Transform>(mine)->position;
        moved = std::max(moved, static_cast<double>(std::fabs(p.x - at.x) + std::fabs(p.y - at.y) + std::fabs(p.z - at.z)));
    }
    std::printf("  crate moved at most %.6f m; %llu ticks skipped, %llu corrections\n", moved, static_cast<unsigned long long>(hitch.skipped),
                static_cast<unsigned long long>(c.stats().corrections - corrections));
    check(hitch.skipped > 0, "the hitch skipped ticks");
    check(c.stats().corrections > corrections, "a correction replayed across them");
    check(moved == 0, "the crate at rest stays where it stands");
}

// A client without ground: its own ship shows what the server sent, its commands go on, and after the hold it predicts again from there.
JAGE_TEST(clock, a_held_prediction_shows_the_servers_states_and_predicts_again_without_a_correction_a_step) {
    ClockRig rig(50);
    rig.join(2.0);
    ClientReplication& c = rig.repl();
    ecs::World& w = rig.client().world();
    ecs::World& there = rig.host.server().world();
    ecs::Entity mine{};
    ecs::Query own(w, ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
    own.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) mine = v.entities()[0]; });
    check(w.alive(mine) && w.has<Simulated>(mine), "the client predicts its ship");
    if (!w.alive(mine)) return;
    const ecs::Entity theirs = rig.host.server().server()->ghost_entity(c.ghost_info(mine).id);
    check(there.alive(theirs), "the server holds it");
    if (!there.alive(theirs)) return;
    std::vector<schema::Vec3> server_was;
    const auto gap = [](const schema::Vec3& a, const schema::Vec3& b) { return static_cast<double>(std::hypot(a.x - b.x, a.y - b.y, a.z - b.z)); };
    for (int i = 0; i < 60; ++i) {
        (void)rig.frame(1000.0 / 60);
        server_was.push_back(there.get_read<scene::Transform>(theirs)->position);
    }
    const std::uint64_t missing = rig.server_stats().inputs_missing, corrections = c.stats().corrections;
    c.hold_prediction(true);
    double off = 0, moved = 0;
    int simulated = 0;
    const schema::Vec3 from = w.get_read<scene::Transform>(mine)->position;
    for (int i = -2; i < 60; ++i) {
        (void)rig.frame(1000.0 / 60);
        server_was.push_back(there.get_read<scene::Transform>(theirs)->position);
        if (i < 0) continue;  // a session step is two frames: the hold shows from its next step
        const schema::Vec3 at = w.get_read<scene::Transform>(mine)->position;
        double nearest = 1e9;
        for (const schema::Vec3& s : server_was) nearest = std::min(nearest, gap(at, s));
        off = std::max(off, nearest);
        moved = std::max(moved, gap(at, from));
        simulated += w.has<Simulated>(mine) ? 1 : 0;
    }
    check(simulated == 0 && c.stats().corrections == corrections, "nothing predicts while it is held");
    check(off < 0.02 && moved > 1, "the ship stands where a server state had it and goes on with them");
    check(rig.server_stats().inputs_missing == missing, "its commands still reach the server in time");
    c.hold_prediction(false);
    (void)rig.run(1.0, 1000.0 / 60);
    const std::uint64_t after = c.stats().corrections - corrections;
    (void)rig.run(1.0, 1000.0 / 60);
    std::printf("  held 60 frames: at most %.4f m off a server state, %.1f m on its way; %llu corrections in the second after it, %llu in the next\n", off, moved,
                static_cast<unsigned long long>(after), static_cast<unsigned long long>(c.stats().corrections - corrections - after));
    check(w.has<Simulated>(mine) && after <= 2 && c.stats().corrections - corrections == after, "it predicts again");
}

// A client stepped by hand behind its server is not ahead of a predicted ghost's new state: counted, and told once with both ticks and how long.
JAGE_TEST(clock, a_clock_not_ahead_is_counted_and_told_once) {
    ClockRig rig(50);
    rig.join(1.0);
    std::vector<std::string> told;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(
        [](const core::Diagnostic& d, void* user) {
            if (d.severity == core::Severity::Warning && d.message.find("not ahead") != std::string_view::npos) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
        },
        &told);
    const std::uint64_t unchecked = rig.repl().stats().reconcile_skipped;
    for (int k = 0; k < 3; ++k) {
        // the simulation steps without the session's clock: one tick while the server runs nine
        for (int i = 0; i < 4; ++i) {
            rig.wait_until(rig.now + 300'000'000);
            (void)rig.client().simulation().run(1);
        }
        rig.last_client = rig.now;
        (void)rig.run(0.5, 1000.0 / 60);
    }
    core::set_diagnostic_sink(before, before_user);
    const std::uint64_t counted = rig.repl().stats().reconcile_skipped - unchecked;
    std::printf("  3 stretches stepped by hand: %llu receives left a new state unchecked, %zu warnings%s%s\n", static_cast<unsigned long long>(counted), told.size(),
                told.empty() ? "" : ": ", told.empty() ? "" : told.front().c_str());
    check(counted >= 3, "each stretch is counted");
    check(told.size() == 1, "one Warning for the connection");
    check(told.empty() || (told.front().find("tick") != std::string::npos && told.front().find(" ms") != std::string::npos), "it names both ticks and how long");
}

// After a slow phase the round trip falls back: the target glides down and the simulation never stands for more than 2 tick periods.
JAGE_TEST(clock, frames_that_turn_fast_after_slow_ones_never_stall_the_simulation) {
    ClockRig rig(50);
    rig.join(1.0);
    (void)rig.run(2.0, 150);
    const std::vector<Frame> f = rig.run(2.0, 1000.0 / 60);
    const Summary s = summarise(f);
    print("170 ms frames, then 16.7 ms", f, s);
    check(s.stood <= 4, "the simulation never stands for more than 4 frames, 2 tick periods at 60 frames a second");
    check(s.not_ahead == 0, "ahead in every frame");
}

// At a cap of one step, every second command packet two ticks late on the way up: the round trip rises a tick and takes the clock a tick
// ahead, the server's least margin falls two, so the lead rises about one tick and the slack returns to its target.
JAGE_TEST(clock, at_a_cap_of_one_step_the_lead_still_adapts) {
    ClockRig rig(50);
    rig.join(1.0);
    ecs::Query rate(rig.client().world(), ecs::QueryDesc{{ecs::type_id<NetTickRate>()}, {}, {}, {}, false});
    rate.each_chunk([](ecs::ChunkView& v) { for (NetTickRate& r : v.get<NetTickRate>()) r.max_steps_per_frame = 1; });
    (void)rig.run(2.0, 1000.0 / 60);
    const Frame before = rig.frame(1000.0 / 60);
    net::SimProfile plain, late;
    plain.latency_ms = 50;
    late.latency_ms = 50 + 2 * kTick;
    std::vector<Frame> f;
    const std::int64_t end = rig.now + 5'000'000'000;
    while (rig.now < end) {
        (void)rig.host.set_profile(0, rig.repl().stats().commands % 2 == 0 ? late : plain, plain);
        f.push_back(rig.frame(1000.0 / 60));
    }
    print("cap 1, every second packet two ticks late", f, summarise(f));
    const double target = static_cast<double>(ClientConfig{}.target_command_slack);
    std::printf("  lead %.2f before, %.2f after; slack %.2f after (target %.2f)\n", before.lead, f.back().lead, f.back().slack, target);
    check(f.back().lead - before.lead >= 0.5 && f.back().lead - before.lead <= 1.5, "the lead rises by 0.5 to 1.5 ticks within 5 s");
    check(std::fabs(f.back().slack - target) < 1.0 / 32, "and the slack ends at its target: the locked count answers it in lattice steps");
}

// A predicted crate despawned and another spawned during a hitch whose correction replays from the skipped ticks: the new crate takes
// the old one's entity slot, and the replay never restores it from the old crate's records.
JAGE_TEST(clock, a_replay_never_restores_a_new_ghost_from_the_record_of_one_in_its_entity_slot) {
    ClockRig rig(50, 30, true);
    ServerReplication& server = *rig.host.server().server();
    ecs::World& sw = rig.host.server().world();
    const ecs::Entity old_crate = server.spawn(kCrate);
    sw.get<scene::Transform>(old_crate)->position = schema::Vec3{12, 0, 7};
    rig.join(1.0);
    ClientReplication& c = rig.repl();
    const ecs::Entity old_mine = c.ghost_entity(server.ghost_info(old_crate).id);
    check(rig.client().world().alive(old_mine), "the client holds the first crate");
    sw.destroy(old_crate);
    (void)rig.run(0.5, 1000.0 / 60);
    check(!rig.client().world().alive(old_mine), "and lets it go");
    const ecs::Entity crate = server.spawn(kCrate);
    sw.get<scene::Transform>(crate)->position = schema::Vec3{40, 0, -3};
    rig.turn = -0.3f;
    const std::uint64_t corrections = c.stats().corrections;
    const Frame hitch = rig.frame(300);
    const ecs::Entity mine = c.ghost_entity(server.ghost_info(crate).id);
    double nearest_old = 1e9;
    for (int i = 0; i < 60 && rig.client().world().alive(mine); ++i) {
        const schema::Vec3 p = rig.client().world().get_read<scene::Transform>(mine)->position;
        nearest_old = std::min(nearest_old, static_cast<double>(std::fabs(p.x - 12) + std::fabs(p.y) + std::fabs(p.z - 7)));
        (void)rig.frame(1000.0 / 60);
    }
    std::printf("  the new crate in slot %u (generation %u, the old %u): %llu ticks skipped, %llu corrections, nearest to the old crate's place %.3f m\n", mine.index,
                mine.generation, old_mine.generation, static_cast<unsigned long long>(hitch.skipped), static_cast<unsigned long long>(c.stats().corrections - corrections), nearest_old);
    check(mine.index == old_mine.index && mine.generation != old_mine.generation, "the new crate takes the old one's entity slot");
    check(hitch.skipped > 0 && c.stats().corrections > corrections, "a correction replayed across skipped ticks");
    check(nearest_old > 1, "the new crate is never put where the old one stood");
}

// Over real UDP on 127.0.0.1 the round trip the clock uses is the route plus at most one client frame and one server frame: the machine's
// clock, so a loaded machine's late pumps raise it: judged as a timing bound, the join within the network budget.
JAGE_TEST(clock, the_round_trip_over_udp_is_the_route_plus_one_client_frame) {
    for (const double frame_ms : {100.0, 150.0}) {
        bool synced = true;
        jage::test::timing_bound("clock.udp round trip at client frames of " + std::to_string(static_cast<int>(frame_ms)) + " ms", jage::test::Bound::AtMost,
                                 frame_ms + 1000.0 / 60 + 1, "ms", [&] {
        const std::int64_t start = jage::platform::monotonic_ns();
        std::int64_t now = 0;
        auto sea = [](Session& s) {
            SeaRules rules;
            rules.push_every = 0;
            install_sea(s, rules);
        };
        SessionOptions so;
        so.role = NetRole::Server;
        so.name = "clock";
        so.clock = [&] { return now; };
        Session server(so);
        check(host(server, "clock"), "a server session is hosted");
        sea(server);
        std::string error;
        check(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
        const net::Address at = server.listen_address();
        SessionOptions co;
        co.role = NetRole::Client;
        co.clock = [&] { return now; };
        Session client(co);
        sea(client);
        check(join(client), "a client session joins");
        std::array<std::uint8_t, net::kConnectTokenBytes> token{};
        net::TokenRequest req;
        req.client_id = 400;
        req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
        req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;
        req.servers = std::span<const net::Address>(&at, 1);
        req.key_id = kLocalKeyId;
        check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
        check(client.connect_udp(token, error), "the client connects");
        std::int64_t next_server = 0, next_client = 0, first = -1;
        for (;;) {
            now = jage::platform::monotonic_ns() - start;
            if (first >= 0 && now - first > 4'000'000'000) break;
            if (first < 0 && now > jage::test::kNetworkBudgetNs) break;
            if (now >= next_server) {
                server.update(now);
                next_server = now + kServerFrame;
            }
            if (now >= next_client) {
                client.update(now);
                if (first < 0 && client.client()->stats().snapshots > 0) first = now;
                next_client = now + static_cast<std::int64_t>((first >= 0 ? frame_ms : 1000.0 / 60) * 1e6);
            }
            jage::platform::sleep_ns(300'000);
        }
        const double rtt = client.client()->stats().rtt_ms;
        std::printf("  UDP, client frames of %.0f ms: the clock's round trip %.1f ms (bound %.1f)\n", frame_ms, rtt, frame_ms + 1000.0 / 60);
        synced = synced && first >= 0 && rtt > 0;
        return rtt > 0 ? rtt : 1e9;
        });
        check(synced, "the client synchronised within the network budget");
    }
}

namespace {

constexpr std::int64_t kTickNs = 1'000'000'000 / 30;

// A server and a client without delay on a stepped clock, one interpolated box the server moves every tick: the target sits on a boundary.
struct GridRig {
    std::int64_t now = 0;
    LocalHost host;
    ecs::Entity box{};
    static LocalHostOptions options(std::int64_t& now, std::uint32_t hz) {
        LocalHostOptions o;
        o.clients = 1;
        o.hz = hz;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.setup = [](Session& s) {
            const ecs::Entity e = s.world().create<scene::Transform>();
            GhostConfig c;
            c.name = "clock.box";
            c.mode = NetGhostMode::Interpolated;
            if (ServerReplication* r = s.server()) (void)r->register_prefab(e, c);
            if (ClientReplication* r = s.client()) {
                (void)r->register_prefab(e, c);
                s.world().add(r->connection(), ecs::type_id<NetInGame>());
            }
        };
        return o;
    }
    explicit GridRig(std::uint32_t hz = 30) : host(options(now, hz)) { box = host.server().server()->spawn(core::fnv1a64("clock.box") & ~(1ull << 63)); }
    NetTick newest() {
        ClientReplication& c = *host.client(0).client();
        return c.ghost_info(c.ghost_entity(host.server().server()->ghost_info(box).id)).newest_tick;
    }
};

}  // namespace

// Client frames of one tick and of half a tick with the target on a boundary, their times moved by 1 ns or 1 ms either way while the
// server pumps on its grid: no step pair after a frame without one, and the box takes one new state a tick.
JAGE_TEST(clock, a_target_on_a_tick_boundary_steps_evenly) {
    for (const std::int64_t frame : {kTickNs, kTickNs / 2})
        for (const std::int64_t moved : {std::int64_t{1}, std::int64_t{1'000'000}})
            for (const std::int64_t first : {std::int64_t{1}, std::int64_t{-1}}) {
                GridRig rig;
                std::int64_t next_server = 0;
                auto client_frame = [&](std::int64_t at) {
                    for (; next_server <= at; next_server += kTickNs / 2) {
                        rig.host.server().world().get<scene::Transform>(rig.box)->position.z += 0.01f;
                        rig.host.update_server(rig.now = next_server);
                    }
                    rig.host.client(0).update(rig.now = at);
                };
                std::int64_t at = 0;
                for (int i = 0; i < 120; ++i) client_frame(at += frame);
                ClientReplication& c = *rig.host.client(0).client();
                const std::uint64_t warm = c.stats().clock_placements;
                std::uint64_t steps = rig.host.client(0).simulation().stats().steps, last_steps = 1;
                std::uint64_t pairs = 0, updates = 0, doubled = 0;
                NetTick last = rig.newest();
                const std::uint32_t server_before = rig.host.server().server()->tick().value;
                for (int i = 0; i < 600; ++i) {
                    at += frame;
                    client_frame(at + (i % 2 == 0 ? first : -first) * moved);
                    const std::uint64_t ran = rig.host.client(0).simulation().stats().steps - steps;
                    steps = rig.host.client(0).simulation().stats().steps;
                    if (ran >= 2 && last_steps == 0) ++pairs;
                    last_steps = ran;
                    const NetTick t = rig.newest();
                    if (t.valid() && t.value != last.value) {
                        ++updates;
                        if (last.valid() && t.since(last) > 1) ++doubled;
                    }
                    last = t;
                }
                const std::uint32_t ticks = rig.host.server().server()->tick().value - server_before;
                std::printf("  frames of %.1f ms moved %lld ns, first %s: %llu step pairs after a frame without one, %llu new states in %u ticks, %llu two at once; %llu ticks skipped, %llu placements then %llu\n",
                            static_cast<double>(frame) / 1e6, static_cast<long long>(moved), first > 0 ? "late" : "early", static_cast<unsigned long long>(pairs),
                            static_cast<unsigned long long>(updates), ticks, static_cast<unsigned long long>(doubled), static_cast<unsigned long long>(c.stats().skipped_ticks),
                            static_cast<unsigned long long>(warm), static_cast<unsigned long long>(c.stats().clock_placements - warm));
                check(warm == 1 && c.stats().clock_placements - warm <= 1, "one placement in the warm-up, at most one more when the frames start to move");
                check(pairs == 0, "no frame runs two steps after one that ran none");
                check(doubled == 0 && updates + 1 >= ticks, "the box takes one new state a tick");
            }
}

namespace {

struct GridRun {
    std::uint64_t pairs = 0, doubled = 0, off = 0, placed_first = 0, placed_after = 0, frames = 0;
    double margin = 1;  // the least distance of the count to a boundary after the first second
};

// Client frames at `frame` ns plus `moved(i)` on a GridRig at `hz`, the server pumping on its grid every half tick: after the first second,
// step pairs after a frame without one, states of the box two at once and step gaps other than `gap` frames.
GridRun grid_run(std::uint32_t hz, std::int64_t frame, int frames, std::uint64_t gap, const std::function<std::int64_t(int)>& moved,
                 std::uint64_t* pairs_counted = nullptr) {
    GridRig rig(hz);
    const std::int64_t tick = 1'000'000'000 / static_cast<std::int64_t>(hz);
    std::int64_t next_server = 0;
    ClientReplication& c = *rig.host.client(0).client();
    std::uint64_t steps = 0, last_steps = 1, pairs_before = 0;
    int last_step = -1;
    NetTick last{};
    GridRun out;
    for (int i = 0; i < frames; ++i) {
        const std::int64_t at = (i + 1) * frame + moved(i);
        for (; next_server <= at; next_server += tick / 2) {
            rig.host.server().world().get<scene::Transform>(rig.box)->position.z += 0.01f;
            rig.host.update_server(rig.now = next_server);
        }
        rig.host.client(0).update(rig.now = at);
        const std::uint64_t ran = rig.host.client(0).simulation().stats().steps - steps;
        steps = rig.host.client(0).simulation().stats().steps;
        const NetTick t = rig.newest();
        if ((i + 1) * frame < 1'000'000'000) {
            out.placed_first = c.stats().clock_placements;
            pairs_before = c.stats().step_pairs;
            last_steps = ran;
            last = t;
            if (ran > 0) last_step = i;
            continue;
        }
        ++out.frames;
        if (ran >= 2 && last_steps == 0) ++out.pairs;
        last_steps = ran;
        if (t.valid() && last.valid() && t.since(last) > 1) ++out.doubled;
        last = t;
        if (ran > 0) {
            if (last_step >= 0 && static_cast<std::uint64_t>(i - last_step) != gap) ++out.off;
            last_step = i;
        }
        out.margin = std::min(out.margin, c.stats().clock_margin_ticks);
    }
    out.placed_after = c.stats().clock_placements - out.placed_first;
    if (pairs_counted != nullptr) *pairs_counted = c.stats().step_pairs - pairs_before;
    return out;
}

}  // namespace

// Frames in turn 0.1 and 2.9 ticks after the one before: the long one runs its ticks after a frame that ran none, and the client's stats
// count every such pair.
JAGE_TEST(clock, the_stats_count_every_step_pair_of_frames_that_come_in_twos) {
    std::uint64_t counted = 0;
    const GridRun r = grid_run(30, kTickNs * 3 / 2, 800, 1, [&](int i) -> std::int64_t { return i % 2 == 0 ? -kTickNs * 7 / 5 : 0; }, &counted);
    std::printf("  frames 0.1 and 2.9 ticks apart in turn: %llu step pairs in %llu frames after the first second, %llu counted\n", static_cast<unsigned long long>(r.pairs),
                static_cast<unsigned long long>(r.frames), static_cast<unsigned long long>(counted));
    check(r.pairs >= 300, "the long frames run their steps after frames that ran none");
    check(counted == r.pairs, "the client's stats count every step pair");
}

// Client frames of a quarter tick half a frame after the server's pumps, 50 ms each way, the transport's clock moved a seeded 0.064
// ticks either way each frame so the round trip moves about 0.008 ticks a sample: every step exactly four frames after the one before.
JAGE_TEST(clock, frames_of_a_quarter_tick_step_every_fourth_frame) {
    GridRig rig;
    core::Rng rng = core::Rng::stream(7, "replication.clock");
    net::SimProfile up, down;
    up.latency_ms = down.latency_ms = 50;
    (void)rig.host.set_profile(0, up, down);
    std::int64_t next_server = 0, at = kTickNs / 8, noise = 0;
    rig.host.client(0).client()->set_transport_clock([&] { return rig.now + noise; });
    auto client_frame = [&](std::int64_t t) {
        for (; next_server <= t; next_server += kTickNs / 2) {
            rig.host.server().world().get<scene::Transform>(rig.box)->position.z += 0.01f;
            rig.host.update_server(rig.now = next_server);
        }
        noise = static_cast<std::int64_t>((rng.chance(0.5) ? 0.064 : -0.064) * static_cast<double>(kTickNs));
        rig.host.client(0).update(rig.now = t);
    };
    for (int i = 0; i < 600; ++i) client_frame(at += kTickNs / 4);
    ClientReplication& c = *rig.host.client(0).client();
    std::uint64_t steps = rig.host.client(0).simulation().stats().steps;
    const std::uint64_t placements = c.stats().clock_placements;
    const double lead = c.stats().lead_ticks;
    int last_step = -1, off = 0, many = 0, moves = 0;
    double rtt = c.stats().rtt_ms, moved_max = 0, moved_sum = 0, margin = 1;
    for (int i = 0; i < 1200; ++i) {
        client_frame(at += kTickNs / 4);
        const std::uint64_t ran = rig.host.client(0).simulation().stats().steps - steps;
        steps = rig.host.client(0).simulation().stats().steps;
        if (const double d = std::fabs(c.stats().rtt_ms - rtt) / kTick; d > 0) {
            moved_max = std::max(moved_max, d);
            moved_sum += d;
            ++moves;
        }
        rtt = c.stats().rtt_ms;
        margin = std::min(margin, c.stats().clock_margin_ticks);
        if (ran > 1) ++many;
        if (ran == 0) continue;
        if (last_step >= 0 && i - last_step != 4) ++off;
        last_step = i;
    }
    const std::uint64_t placed = c.stats().clock_placements - placements;
    std::printf("  frames of a quarter tick: %d steps not four frames after the one before, %d frames of more than one step, %llu placements; "
                "round trip %.2f ms moved %.4f ticks a sample on average, %.4f at most, over %d samples; lead %.3f then %.3f\n",
                off, many, static_cast<unsigned long long>(placed), rtt, moves == 0 ? 0.0 : moved_sum / moves, moved_max, moves, lead, c.stats().lead_ticks);
    std::printf("  the count stood at least %.3f ticks off a boundary\n", margin);
    check(moves >= 100 && moved_max >= 0.006, "the round trip moves by the injected noise");
    check(off == 0 && many == 0, "every step exactly four frames after the one before");
    check(placed <= 1, "the held estimate is placed at most once");
}

// Client frames of half a tick drawn across a boundary by a quarter tick over 300 frames, both ways, the server on its grid: the count
// is locked to the client's own frames, so the crossing costs no irregular frame.
JAGE_TEST(clock, a_phase_drawn_across_a_boundary_runs_no_irregular_frame) {
    for (const double way : {1.0, -1.0}) {
        GridRig rig;
        std::int64_t next_server = 0, at = 0;
        auto client_frame = [&](std::int64_t t) {
            for (; next_server <= t; next_server += kTickNs / 2) {
                rig.host.server().world().get<scene::Transform>(rig.box)->position.z += 0.01f;
                rig.host.update_server(rig.now = next_server);
            }
            rig.host.client(0).update(rig.now = t);
        };
        for (int i = 0; i < 240; ++i) client_frame(at += kTickNs / 2);
        std::uint64_t steps = rig.host.client(0).simulation().stats().steps;
        int irregular = 0;
        std::int64_t last_ran = -1;
        for (int i = 0; i < 300; ++i) {
            at += kTickNs / 2;
            client_frame(at + static_cast<std::int64_t>(way * static_cast<double>(kTickNs) / 4 * i / 299));
            const auto ran = static_cast<std::int64_t>(rig.host.client(0).simulation().stats().steps - steps);
            steps = rig.host.client(0).simulation().stats().steps;
            if (last_ran >= 0 && ran == last_ran) ++irregular;
            last_ran = ran;
        }
        std::printf("  half-tick frames drawn %s across a boundary: %d irregular frames\n", way > 0 ? "forward" : "back", irregular);
        check(irregular == 0, "no irregular frame: the count follows the client's frames");
    }
}

// Frames of one tick and of half a tick whose times jitter from the first frame, by a seeded 2 ms either way and by 1 ms early and late
// in turn, at 30 and 60 Hz ticks: after the first second no step pair and no two states at once.
JAGE_TEST(clock, a_standing_client_with_frame_jitter_steps_evenly) {
    for (const std::uint32_t hz : {30u, 60u})
        for (const int per_tick : {1, 2})
            for (const int mode : {0, 1, 2}) {
                core::Rng rng = core::Rng::stream(11, "replication.clock.frame_jitter");
                const std::int64_t tick = 1'000'000'000 / static_cast<std::int64_t>(hz);
                const GridRun r = grid_run(hz, tick / per_tick, 1200, static_cast<std::uint64_t>(per_tick), [&](int i) -> std::int64_t {
                    if (mode == 0) return static_cast<std::int64_t>(rng.uniform(-2e6, 2e6));
                    return (i % 2 == 0) == (mode == 1) ? -1'000'000 : 1'000'000;
                });
                std::printf("  %u Hz tick, frames of %s, %s: %llu step pairs, %llu states two at once, %llu steps out of rhythm in %llu frames after the first second; "
                            "%llu placements in it, %llu after; the count at least %.3f ticks off a boundary\n",
                            hz, per_tick == 1 ? "a tick" : "half a tick", mode == 0 ? "2 ms either way" : mode == 1 ? "1 ms early first" : "1 ms late first",
                            static_cast<unsigned long long>(r.pairs), static_cast<unsigned long long>(r.doubled), static_cast<unsigned long long>(r.off),
                            static_cast<unsigned long long>(r.frames), static_cast<unsigned long long>(r.placed_first), static_cast<unsigned long long>(r.placed_after), r.margin);
                check(r.pairs == 0, "no frame runs two steps after one that ran none");
                check(r.doubled == 0, "the box takes one new state a tick");
            }
}

// One-tick frames that stand on the arrival of the snapshots, half a tick after the server's grid and a sixteenth to either side, and off
// it, under the same jitter: the box takes one new state a frame in all of them.
JAGE_TEST(clock, a_client_on_the_snapshot_arrivals_takes_one_state_a_frame) {
    for (const std::uint32_t hz : {30u, 60u})
        for (const std::int64_t sixteenths : {0, 7, 8, 9})
            for (const int mode : {0, 1, 2}) {
                core::Rng rng = core::Rng::stream(11, "replication.clock.frame_jitter");
                const std::int64_t tick = 1'000'000'000 / static_cast<std::int64_t>(hz);
                const GridRun r = grid_run(hz, tick, 1200, 1, [&](int i) -> std::int64_t {
                    const std::int64_t moved = mode == 0 ? static_cast<std::int64_t>(rng.uniform(-2e6, 2e6)) : (i % 2 == 0) == (mode == 1) ? -1'000'000 : 1'000'000;
                    return sixteenths * tick / 16 + moved;
                });
                std::printf("  %u Hz, %lld/16 tick after the grid, %s: %llu states two at once, %llu step pairs in %llu frames after the first second\n", hz,
                            static_cast<long long>(sixteenths), mode == 0 ? "2 ms either way" : mode == 1 ? "1 ms early first" : "1 ms late first",
                            static_cast<unsigned long long>(r.doubled), static_cast<unsigned long long>(r.pairs), static_cast<unsigned long long>(r.frames));
                check(r.doubled == 0, "the box takes one new state a frame");
                check(r.pairs == 0, "no frame runs two steps after one that ran none");
            }
}

// The same client on the arrivals while the server sends an event before every pump: what comes behind a waiting snapshot waits with it,
// and every event arrives once and in order.
JAGE_TEST(clock, events_behind_a_waiting_snapshot_arrive_once_and_in_order) {
    GridRig rig;
    std::int64_t next_server = 0;
    std::uint32_t sent = 0, taken = 0, wrong = 0;
    for (int i = 0; i < 600; ++i) {
        const std::int64_t at = (i + 1) * kTickNs + kTickNs / 2 + (i % 2 == 0 ? -1'000'000 : 1'000'000);
        for (; next_server <= at; next_server += kTickNs / 2) {
            rig.host.server().world().get<scene::Transform>(rig.box)->position.z += 0.01f;
            if (i >= 60) check(rig.host.server().server()->send(ClockNote{++sent}), "the server sends an event");
            rig.host.update_server(rig.now = next_server);
        }
        rig.host.client(0).update(rig.now = at);
        for (const ReceivedEvent& e : rig.host.client(0).received_since_read()) {
            if (e.type != schema::type_hash_of<ClockNote>() || e.value.size() < sizeof(ClockNote)) continue;
            ClockNote note;
            std::memcpy(&note, e.value.data(), sizeof note);
            if (note.n != ++taken) ++wrong;
        }
    }
    std::printf("  %u events sent, %u taken, %u out of order\n", sent, taken, wrong);
    check(sent > 1000 && taken + 6 >= sent, "every event arrives but the last frames'");
    check(wrong == 0, "each once and in the order the server sent them");
}

// A server and its own player in one process, both once a frame of one tick, the frame times moved by a seeded 2 ms or by 1 ms early and
// late in turn: after the first second every frame runs one server step and the player's box takes one new state.
JAGE_TEST(clock, a_server_inside_a_player_steps_once_a_frame_of_one_tick) {
    for (const std::uint32_t hz : {30u, 60u})
        for (const int mode : {0, 1, 2}) {
            core::Rng rng = core::Rng::stream(7, "replication.clock.server_frames");
            const std::int64_t tick = 1'000'000'000 / static_cast<std::int64_t>(hz);
            GridRig rig(hz);
            std::uint64_t none = 0, more = 0, doubled = 0, frames = 0, steps = 0;
            NetTick last{};
            for (int i = 0; i < 1200; ++i) {
                const std::int64_t moved = mode == 0 ? static_cast<std::int64_t>(rng.uniform(-2e6, 2e6)) : (i % 2 == 0) == (mode == 1) ? -1'000'000 : 1'000'000;
                rig.host.server().world().get<scene::Transform>(rig.box)->position.z += 0.01f;
                rig.host.update_server(rig.now = (i + 1) * tick + moved);
                rig.host.client(0).update(rig.now);
                const std::uint64_t ran = rig.host.server().simulation().step() - steps;
                steps = rig.host.server().simulation().step();
                const NetTick t = rig.newest();
                if ((i + 1) * tick >= 1'000'000'000) {
                    ++frames;
                    if (ran == 0) ++none;
                    if (ran > 1) ++more;
                    if (t.valid() && last.valid() && t.since(last) > 1) ++doubled;
                }
                last = t;
            }
            std::printf("  %u Hz server, frames of a tick, %s: %llu frames without a step, %llu of two or more, %llu states two at once in %llu frames after the first second\n", hz,
                        mode == 0 ? "2 ms either way" : mode == 1 ? "1 ms early first" : "1 ms late first", static_cast<unsigned long long>(none), static_cast<unsigned long long>(more),
                        static_cast<unsigned long long>(doubled), static_cast<unsigned long long>(frames));
            check(none == 0 && more == 0, "every frame of the server runs one step");
            check(doubled == 0, "the box takes one new state a frame");
        }
}

// The step count against its bare schedule, floor(m 10^9 / hz) after the first update: frames under a tick or of a tick and a half and more
// run the schedule's steps frame by frame; the frames between stand at most one step behind it and never run 2 after 0.
JAGE_TEST(clock, a_step_count_keeps_its_schedule_and_never_runs_two_after_none) {
    struct Plain {
        std::int64_t start = -1;
        std::uint64_t taken = 0;
        std::uint64_t due(std::int64_t now, std::uint64_t hz) {
            if (start < 0) start = now;
            const std::uint64_t total = jage::sim::steps_within(now + 1 - start, hz), owed = total - taken;
            taken = total;
            return owed;
        }
    };
    struct Row {
        std::int64_t per_mille;
        double jitter;
        bool same;  // step for step the schedule
    };
    core::Rng rng = core::Rng::stream(3, "replication.clock.schedule");
    for (const std::uint64_t hz : {30u, 60u})
        for (const Row& row : {Row{1000, 0, true}, Row{500, 1e6, true}, Row{250, 1e6, true}, Row{800, 0, true}, Row{2000, 1e6, true}, Row{3000, 1e6, true}, Row{1000, 2e6, false}, Row{1200, 1e6, false}}) {
            StepCount count;
            Plain plain;
            std::uint64_t off = 0, ran = 0, share = 0, far = 0, pairs = 0, before = 1;
            for (std::int64_t i = 0; i < 4000; ++i) {
                const std::int64_t at = 1'000'000'000 / static_cast<std::int64_t>(hz) * row.per_mille / 1000 * (i + 1) + static_cast<std::int64_t>(rng.uniform(-row.jitter, row.jitter));
                const std::uint64_t now = count.due(at, at + 1, hz, 8), due = plain.due(at, hz);
                if (now != due) ++off;
                ran += now;
                share += due;
                if (share < ran || share - ran > 1) ++far;
                if (now >= 2 && before == 0) ++pairs;
                before = now;
            }
            std::printf("  %llu Hz, frames of %.2f ticks, %.0f ms either way: %llu of 4000 off the schedule, %llu of two steps after one of none\n", static_cast<unsigned long long>(hz),
                        static_cast<double>(row.per_mille) / 1000, row.jitter / 1e6, static_cast<unsigned long long>(off), static_cast<unsigned long long>(pairs));
            check(row.same ? off == 0 : pairs == 0, row.same ? "every frame runs its share of the schedule" : "no two steps after a frame without one");
            check(far == 0, "at most one step behind the schedule");
        }
}

// Bug: a lone early frame put the count a step behind and a later frame ran two to catch up, so remote clients moved their lead.
// One frame in 450 early: one frame without a step in all. Frames that drift across the boundaries run only the steps the drift adds.
JAGE_TEST(clock, a_lone_early_frame_moves_the_step_count_once) {
    struct Row {
        double ticks, jitter;
        std::uint64_t none, two;  // the most frames of none and of two or more
    };
    for (const std::uint64_t hz : {30u, 60u})
        for (const Row& row : {Row{1, 0, 1, 0}, Row{60 / 59.94, 0.3e6, 1, 5}, Row{60 / 60.3, 1e6, 21, 0}}) {
            core::Rng rng = core::Rng::stream(5, "replication.clock.lone");
            StepCount count;
            std::uint64_t none = 0, two = 0;
            (void)count.due(0, 1, hz, 8);
            for (int i = 1; i <= 4000; ++i) {
                const double moved = row.jitter > 0 ? rng.uniform(-row.jitter, row.jitter) : i % 450 == 0 ? -1e6 : 2e6;
                const auto at = static_cast<std::int64_t>(static_cast<double>(i) * row.ticks * 1e9 / static_cast<double>(hz) + moved);
                const std::uint64_t ran = count.due(at, at + 1, hz, 8);
                if (ran == 0) ++none;
                if (ran >= 2) ++two;
            }
            std::printf("  %llu Hz, frames of %.4f ticks: %llu of 4000 without a step, %llu of two\n", static_cast<unsigned long long>(hz), row.ticks, static_cast<unsigned long long>(none),
                        static_cast<unsigned long long>(two));
            check(none <= row.none && two <= row.two, "one move for a lone early frame, one a passed boundary for a drift");
        }
}

namespace {

// One client of the box (or of the sea with its helm held: commands) behind `latency_ms` each way on a stepped clock, frames of `frame_ns`
// with a seeded 2 ms either way (`jitter` 1) or 1 ms early first (2); what changes in the run is `change`.
struct LatticeCase {
    enum class Change { None, DoubleRate, HalfScale, NewServer };
    std::uint32_t hz = 30;
    std::int64_t frame_ns = kTickNs;
    int frames = 1200;
    int jitter = 0;
    double latency_ms = 0;
    bool sea = false;
    int late_every = 0;  // every this many frames one comes `late_ms` late
    double late_ms = 0;
    Change change = Change::None;  // frames 400 to 799 at twice the rate or half the time scale; a server over UDP from frame 600
    double ship_after_lock_ms = -1;  // the own ship takes inputs only this long after the count's first lock
};

struct LatticeOut {
    std::uint64_t pairs = 0, frames = 0, outside = 0;  // after the first second; outside: frames off floor and ceiling of their ticks
    std::uint64_t synced_pairs = 0;                     // after the first second, of frames that began synchronised
    std::uint64_t early_pairs = 0, early_frames = 0;    // of the frames before the first snapshot
    std::uint64_t late = 0;                             // the server's late inputs
    double slack = 0, slack_after = 1e9;                // at the end; least from 3 s after the first command
    int lock_frame = -1, command_frame = -1;
    std::uint64_t unlocked_after_lock = 0;              // synchronised frames whose count stood unlocked after its first lock
    bool switched = false;                              // a NewServer case's client ends synchronised to the second server
    double interp_before = 0, interp_second = 0;        // NewServer: the timeline in the frame before the switch and 60 frames on the second
    std::uint32_t confirmed_second = 0;                 // NewServer: the newest snapshot tick in that frame
};

LatticeOut lattice_run(const LatticeCase& c) {
    std::int64_t now = 0;
    const auto setup = [sea = c.sea](Session& s) {
        if (sea) {
            SeaRules rules;
            rules.npcs = 2;
            rules.push_every = 0;
            install_sea(s, rules);
            return;
        }
        const ecs::Entity e = s.world().create<scene::Transform>();
        GhostConfig g;
        g.name = "clock.box";
        g.mode = NetGhostMode::Interpolated;
        if (ServerReplication* r = s.server()) (void)r->register_prefab(e, g);
        if (ClientReplication* r = s.client()) {
            (void)r->register_prefab(e, g);
            s.world().add(r->connection(), ecs::type_id<NetInGame>());
        }
    };
    LocalHostOptions o;
    o.clients = 1;
    o.hz = c.hz;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = setup;
    LocalHost host(o);
    const std::uint64_t box_type = core::fnv1a64("clock.box") & ~(1ull << 63);
    ecs::Entity box{}, box2{};
    if (!c.sea) box = host.server().server()->spawn(box_type);
    if (c.latency_ms > 0) {
        net::SimProfile link;
        link.latency_ms = c.latency_ms;
        (void)host.set_profile(0, link, link);
    }
    std::unique_ptr<Session> second;
    const std::int64_t tick = 1'000'000'000 / static_cast<std::int64_t>(c.hz);
    const double r = static_cast<double>(c.frame_ns) / static_cast<double>(tick);
    const auto lo = static_cast<std::uint64_t>(std::floor(r + 1e-6)), hi = static_cast<std::uint64_t>(std::ceil(r - 1e-6));
    core::Rng rng = core::Rng::stream(11, "replication.clock.frame_jitter");
    std::int64_t next_server = 0, frame_sum = 0;
    std::uint64_t steps = 0, last_steps = 1;
    LatticeOut out;
    const auto auto_targets = [&host](bool on) {
        ecs::Query q(host.client(0).world(), ecs::QueryDesc{{ecs::type_id<NetAutoCommandTarget>()}, {}, {}, {}, true});
        q.each_chunk([&](ecs::ChunkView& v) {
            for (NetAutoCommandTarget& t : v.get<NetAutoCommandTarget>()) t.enabled = on;
        });
    };
    if (c.ship_after_lock_ms >= 0) auto_targets(false);
    std::int64_t lock_at = -1, command_at = -1;
    bool shipped = c.ship_after_lock_ms < 0;
    int second_frames = 0;
    const auto on_second = [&] {
        const net::Client* tc = host.client(0).transport_client();
        return second && tc != nullptr && tc->state() == net::ClientState::Connected && tc->server_address() == second->listen_address() && host.client(0).client()->synchronised();
    };
    for (int i = 0; i < c.frames; ++i) {
        std::int64_t moved = 0;
        if (c.jitter == 1) moved = static_cast<std::int64_t>(rng.uniform(-2e6, 2e6));
        else if (c.jitter == 2) moved = i % 2 == 0 ? -1'000'000 : 1'000'000;
        if (c.late_every > 0 && i % c.late_every == c.late_every - 1) moved += static_cast<std::int64_t>(c.late_ms * 1e6);
        const bool mid = i >= 400 && i < 800;
        if (c.change == LatticeCase::Change::HalfScale && (i == 400 || i == 800)) {
            (void)host.server().simulation().set_time_scale(i == 400 ? 0.5 : 1.0);
            (void)host.client(0).simulation().set_time_scale(i == 400 ? 0.5 : 1.0);
        }
        if (c.change == LatticeCase::Change::NewServer && i == 600) {
            SessionOptions so;
            so.role = NetRole::Server;
            so.hz = c.hz;
            so.clock = [&now] { return now; };
            so.name = "second";
            second = std::make_unique<Session>(so);
            check(jage::replication::host(*second, "second"), "a second server is hosted");
            setup(*second);
            std::string error;
            check(second->listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
            const net::Address addr = second->listen_address();
            std::array<std::uint8_t, net::kConnectTokenBytes> token{};
            net::TokenRequest req;
            req.client_id = 300;
            req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
            req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;
            req.servers = std::span<const net::Address>(&addr, 1);
            req.key_id = kLocalKeyId;
            check(net::issue_connect_token(local_token_key(), req, token), "a token is issued");
            if (!c.sea) box2 = second->server()->spawn(box_type);
            check(host.client(0).switch_server(token, error), "the client switches to the second server");
        }
        frame_sum += c.change == LatticeCase::Change::DoubleRate && mid ? c.frame_ns / 2 : c.frame_ns;
        const std::int64_t at = frame_sum + moved;
        for (; next_server <= at; next_server += tick / 2) {
            if (second) {
                if (!c.sea) second->world().get<scene::Transform>(box2)->position.z += 0.01f;
                second->update(now = next_server);
                // until the switch completes the datagrams get real time to arrive, whatever the frames' pace
                jage::platform::sleep_ns(on_second() ? 150'000 : 5'000'000);
            } else {
                if (!c.sea) host.server().world().get<scene::Transform>(box)->position.z += 0.01f;
                host.update_server(now = next_server);
            }
        }
        if (c.sea) {
            ecs::World& cw = host.client(0).world();
            const ecs::Entity conn = host.client(0).client()->connection();
            if (cw.alive(conn))
                if (const NetCommandTarget* t = cw.get_read<NetCommandTarget>(conn); t != nullptr && t->target.id != 0)
                    if (SeaHelm* h = cw.get<SeaHelm>(ecs::Entity::from_id(t->target.id))) {
                        h->turn = 0.3f;
                        h->throttle = 1;
                    }
        }
        if (!shipped && lock_at >= 0 && at >= lock_at + static_cast<std::int64_t>(c.ship_after_lock_ms * 1e6)) {
            auto_targets(true);
            shipped = true;
        }
        const ClientReplication& cr = *host.client(0).client();
        const bool synced = cr.synchronised();
        host.client(0).update(now = at);
        if (c.change == LatticeCase::Change::NewServer) {
            const NetTime t = net_time(host.client(0).world());
            const double shown = t.interpolation_tick.value == 0 ? 0 : static_cast<double>(t.interpolation_tick.value) - 1 + static_cast<double>(t.interpolation_fraction);
            if (i == 599) out.interp_before = shown;
            if (on_second() && ++second_frames == 60) {
                out.interp_second = shown;
                out.confirmed_second = t.confirmed_tick.value;
            }
        }
        const std::uint64_t ran = host.client(0).simulation().stats().steps - steps;
        steps = host.client(0).simulation().stats().steps;
        if (lock_at < 0 && cr.stats().clock_locked) {
            lock_at = at;
            out.lock_frame = i;
            out.unlocked_after_lock = cr.stats().clock_unlocked_frames;
        }
        if (command_at < 0 && cr.stats().command_groups > 0) {
            command_at = at;
            out.command_frame = i;
        }
        if (command_at >= 0 && at >= command_at + 3'000'000'000) out.slack_after = std::min(out.slack_after, cr.stats().command_slack);
        if (!synced && !second) {
            ++out.early_frames;
            if (ran >= 2 && last_steps == 0 && i > 0) ++out.early_pairs;
        }
        if (frame_sum < 1'000'000'000) {
            last_steps = ran;
            continue;
        }
        ++out.frames;
        if (ran >= 2 && last_steps == 0) ++out.pairs;
        if (ran >= 2 && last_steps == 0 && synced) ++out.synced_pairs;
        last_steps = ran;
        if (!mid && (ran < lo || ran > hi)) ++out.outside;
    }
    out.slack = host.client(0).client()->stats().command_slack;
    out.unlocked_after_lock = out.lock_frame < 0 ? 0 : host.client(0).client()->stats().clock_unlocked_frames - out.unlocked_after_lock;
    if (const ServerReplication* sr = host.server().server()) out.late = sr->stats().inputs_late;
    out.switched = on_second();
    return out;
}

}  // namespace

// One frame in 97 comes 6 ms late, one-tick frames at 60 Hz, 1 ms early first, 50 ms each way: a stray leaves the lock standing.
JAGE_TEST(clock, one_late_frame_in_97_runs_no_step_pair) {
    LatticeCase c;
    c.hz = 60;
    c.frame_ns = 1'000'000'000 / 60;
    c.jitter = 2;
    c.latency_ms = 50;
    c.late_every = 97;
    c.late_ms = 6;
    const LatticeOut o = lattice_run(c);
    std::printf("  one frame in 97 6 ms late: %llu step pairs in %llu frames after the first second, %llu frames not locked after the first lock\n",
                static_cast<unsigned long long>(o.pairs), static_cast<unsigned long long>(o.frames), static_cast<unsigned long long>(o.unlocked_after_lock));
    check(o.pairs == 0, "no step pair");
    check(o.lock_frame >= 0 && o.unlocked_after_lock == 0, "the late frame is a stray: the lattice stays locked");
}

// One-tick frames at 30 Hz, 1 ms early first, that run at twice the rate from frame 400 to 799 and back: the lattice moves twice and
// each move relocks without a step pair.
JAGE_TEST(clock, frames_that_double_their_rate_and_return_run_no_step_pair) {
    LatticeCase c;
    c.jitter = 2;
    c.change = LatticeCase::Change::DoubleRate;
    const LatticeOut o = lattice_run(c);
    std::printf("  30 fps to 60 fps and back: %llu step pairs in %llu frames after the first second\n", static_cast<unsigned long long>(o.pairs), static_cast<unsigned long long>(o.frames));
    check(o.pairs == 0, "no step pair across either change of the rate");
}

// The same frames with the time scale at 0.5 from frame 400 to 799: the lattice in ticks halves and returns without a step pair.
JAGE_TEST(clock, a_time_scale_of_one_half_and_back_runs_no_step_pair) {
    LatticeCase c;
    c.jitter = 2;
    c.change = LatticeCase::Change::HalfScale;
    const LatticeOut o = lattice_run(c);
    std::printf("  time scale 1 to 0.5 and back: %llu step pairs in %llu frames after the first second\n", static_cast<unsigned long long>(o.pairs), static_cast<unsigned long long>(o.frames));
    check(o.pairs == 0, "no step pair across either change of the scale");
}

// One-tick frames, a seeded 2 ms either way, switch at frame 600 to a server over UDP: neither the count before the new connection's
// first snapshot nor the locked one after it runs two steps after a frame without one.
JAGE_TEST(clock, a_server_switch_costs_no_step_pair) {
    LatticeCase c;
    c.jitter = 1;
    c.change = LatticeCase::Change::NewServer;
    const LatticeOut o = lattice_run(c);
    std::printf("  a server switch at frame 600: %llu step pairs (%llu synchronised) in %llu frames after the first second\n", static_cast<unsigned long long>(o.pairs),
                static_cast<unsigned long long>(o.synced_pairs), static_cast<unsigned long long>(o.frames));
    check(o.switched, "the client ends synchronised to the second server");
    check(o.pairs == 0, "no step pair, the frames before the new server's first snapshot among them");
}

// A first connection over 200 ms each way, frames of a tick and of half a tick with a seeded 2 ms either way or 1 ms early first: no step
// pair in the frames before the first snapshot.
JAGE_TEST(clock, a_first_connection_runs_no_step_pair_before_its_first_snapshot) {
    for (const std::uint32_t hz : {30u, 60u})
        for (const int per_tick : {1, 2})
            for (const int jitter : {1, 2}) {
                LatticeCase c;
                c.hz = hz;
                c.frame_ns = 1'000'000'000 / static_cast<std::int64_t>(hz) / per_tick;
                c.frames = 3 * static_cast<int>(hz) * per_tick;
                c.jitter = jitter;
                c.latency_ms = 200;
                const LatticeOut o = lattice_run(c);
                std::printf("  %u Hz, frames of %s, %s: %llu step pairs in %llu frames before the first snapshot\n", hz, per_tick == 1 ? "a tick" : "half a tick",
                            jitter == 1 ? "2 ms either way" : "1 ms early first", static_cast<unsigned long long>(o.early_pairs), static_cast<unsigned long long>(o.early_frames));
                check(o.early_frames >= static_cast<std::uint64_t>(hz * static_cast<unsigned>(per_tick)) / 2, "the client waits half a second or more for its first snapshot");
                check(o.early_pairs == 0, "no frame runs two steps after one that ran none");
            }
}

// The second server's ticks begin at 1 where the first's stood near 600: the timeline starts anew at the second's first snapshot.
JAGE_TEST(clock, a_switch_to_a_server_with_lower_ticks_starts_the_remote_timeline_at_its_ticks) {
    LatticeCase c;
    c.change = LatticeCase::Change::NewServer;
    const LatticeOut o = lattice_run(c);
    const double behind = static_cast<double>(o.confirmed_second) - o.interp_second;
    std::printf("  a switch to a server with lower ticks: the timeline at %.2f before it, at %.2f 60 frames on the second server, %.2f ticks behind its newest snapshot %u\n", o.interp_before,
                o.interp_second, behind, o.confirmed_second);
    check(o.switched, "the client ends synchronised to the second server");
    check(o.interp_before > 500, "before the switch the timeline ran on the first server's ticks");
    check(o.interp_second > 1 && o.interp_second < o.interp_before - 300, "on the second server the timeline runs on that server's lower ticks");
    check(behind >= 1 && behind <= 12, "its delay behind the newest snapshot");
}

// 59.94 frames a second on a 30 Hz tick with the helm held, 50 ms each way, 10000 frames: the slack moves count and lead together by
// lattice steps, so no step pair and no frame off the floor and ceiling of its ticks.
JAGE_TEST(clock, frames_at_59_94_on_a_30_hz_tick_with_commands_step_evenly) {
    LatticeCase c;
    c.frame_ns = static_cast<std::int64_t>(1e9 / 59.94);
    c.frames = 10000;
    c.latency_ms = 50;
    c.sea = true;
    const LatticeOut o = lattice_run(c);
    std::printf("  59.94 fps on 30 Hz with commands: %llu step pairs, %llu frames outside floor and ceiling in %llu frames after the first second; slack %.2f\n",
                static_cast<unsigned long long>(o.pairs), static_cast<unsigned long long>(o.outside), static_cast<unsigned long long>(o.frames), o.slack);
    check(o.pairs == 0, "no step pair");
    check(o.outside == 0, "every frame runs the floor or the ceiling of its ticks");
}

// 30.3 frames a second on a 30 Hz tick and 61 on 60 Hz with the helm held, 4000 frames: never locked, the client drifts across the
// server's pump and its slack sweeps by a tick, which moves the lead too little to run an irregular frame.
JAGE_TEST(clock, frames_off_the_tick_with_commands_step_evenly) {
    struct Row {
        double fps;
        std::uint32_t hz;
        double latency_ms;
    };
    for (const Row& row : {Row{30.3, 30, 50}, Row{61, 60, 56}}) {
        LatticeCase c;
        c.hz = row.hz;
        c.frame_ns = static_cast<std::int64_t>(1e9 / row.fps);
        c.frames = 4000;
        c.latency_ms = row.latency_ms;
        c.sea = true;
        const LatticeOut o = lattice_run(c);
        std::printf("  %.1f fps on %u Hz with commands: %llu frames outside floor and ceiling, %llu step pairs in %llu frames after the first second; slack %.2f, %llu inputs late\n", row.fps, row.hz,
                    static_cast<unsigned long long>(o.outside), static_cast<unsigned long long>(o.pairs), static_cast<unsigned long long>(o.frames), o.slack,
                    static_cast<unsigned long long>(o.late));
        check(o.lock_frame < 0, "the count finds no lock");
        check(o.pairs == 0, "no step pair");
        check(o.outside <= 2, "the frames run the floor or the ceiling of their ticks");
        check(o.slack >= 1, "the slack holds");
    }
}

// Frames of 60 Hz on a 30 Hz and a 60 Hz tick without delay, the rig of `layers`: from its first synchronised frame the client takes
// each snapshot in the frame it arrives, never standing more than the one just sent behind the server.
JAGE_TEST(clock, a_client_takes_each_snapshot_in_the_frame_it_arrives) {
    for (const std::uint32_t hz : {30u, 60u}) {
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 1;
        o.hz = hz;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.setup = [](Session& s) {
            if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
        };
        LocalHost host(o);
        const ServerReplication& server = *host.server().server();
        const ClientReplication& client = *host.client(0).client();
        std::uint64_t behind = 0, synced = 0;
        for (int f = 0; f < 600; ++f) {
            host.update(now += 1'000'000'000 / 60);
            if (!client.synchronised()) continue;
            ++synced;
            behind = std::max(behind, server.stats().snapshots - client.stats().snapshots);
        }
        std::printf("  %u Hz tick, 60 fps: at most %llu snapshots behind the server's sends in %llu synchronised frames\n", hz, static_cast<unsigned long long>(behind),
                    static_cast<unsigned long long>(synced));
        check(synced > 500, "the client synchronises");
        check(behind <= 1, "no snapshot waits a frame for its step");
    }
}

// The own ship takes inputs 2 s after the count's first lock, 100 and 400 ms round trip, one-tick and half-tick frames at 30 Hz: the
// lock formed before any command, the first slack reading moves count and lead by a lattice step, and no input comes late.
JAGE_TEST(clock, a_ship_that_arrives_after_the_lock_keeps_its_command_slack) {
    for (const double way : {50.0, 200.0}) {
        for (const bool half : {false, true}) {
            LatticeCase c;
            c.frame_ns = half ? kTickNs / 2 : kTickNs;
            c.frames = half ? 1800 : 900;
            c.jitter = half ? 1 : 2;
            c.latency_ms = way;
            c.sea = true;
            c.ship_after_lock_ms = 2000;
            const LatticeOut o = lattice_run(c);
            std::printf("  %s frames, %.0f ms round trip: locked at frame %d, first command at frame %d; %llu step pairs of the synchronised count, %llu late, "
                        "slack from 3 s after the first command at least %.2f\n",
                        half ? "half-tick" : "one-tick", 2 * way, o.lock_frame, o.command_frame, static_cast<unsigned long long>(o.synced_pairs),
                        static_cast<unsigned long long>(o.late), o.slack_after);
            check(o.lock_frame >= 0 && o.command_frame > o.lock_frame, "the count locks before the first command");
            check(o.synced_pairs == 0, "no step pair of the synchronised count");
            check(o.late == 0, "no input comes late");
            check(o.slack_after >= 1, "from 3 s after the first command the slack stays at least a tick");
        }
    }
}

// A held client step names its frame as a stall once; a clock fault on normal frames keeps the fault wording and is not hidden by a stall.
JAGE_TEST(clock, a_held_step_names_its_frame_as_a_stall_and_a_clock_fault_keeps_its_wording) {
    struct Hold {
        ClockRig* rig = nullptr;
        std::int64_t ns = 0;
    };
    auto add_hold = [](ClockRig& rig, Hold& hold) {
        hold.rig = &rig;
        jage::sim::System sys;
        sys.name = "clock.test.hold";
        sys.subsystem = "net";
        sys.group = jage::sim::Group::Simulation;
        sys.user = &hold;
        sys.main = [](ecs::World&, const jage::sim::Tick&, void* user) {
            Hold& h = *static_cast<Hold*>(user);
            if (h.ns <= 0) return;
            const std::int64_t wait = h.ns;
            h.ns = 0;
            h.rig->wait_until(h.rig->now + wait);
        };
        (void)rig.client().simulation().add(std::move(sys));
    };
    auto capture = [](std::vector<std::string>& out) {
        void* before_user = nullptr;
        const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
        core::set_diagnostic_sink(
            [](const core::Diagnostic& d, void* user) {
                if (d.severity == core::Severity::Warning && d.message.find("not ahead") != std::string_view::npos)
                    static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
            },
            &out);
        return std::pair{before, before_user};
    };

    // 1. A 200 ms held client step inside a 2-step frame gives the stall wording once; a later fault on normal frames is still told.
    {
        ClockRig rig(10);
        rig.join(1.0);
        Hold hold;
        add_hold(rig, hold);
        std::vector<std::string> told;
        const auto [before, before_user] = capture(told);

        hold.ns = 200'000'000;
        const Frame held = rig.frame(80);
        rig.last_client = rig.now;
        (void)rig.run(0.5, 1000.0 / 60);

        hold.ns = 200'000'000;
        (void)rig.frame(80);
        rig.last_client = rig.now;
        (void)rig.run(0.5, 1000.0 / 60);

        for (int i = 0; i < 6; ++i) (void)rig.host.server().simulation().run(1);
        (void)rig.run(0.5, 1000.0 / 60);

        core::set_diagnostic_sink(before, before_user);
        std::printf("  held step + later fault (%llu steps in held frame): %zu warnings\n", static_cast<unsigned long long>(held.steps), told.size());
        for (const std::string& line : told) std::printf("    %s\n", line.c_str());
        check(held.steps == 2, "the held frame ran two steps");
        check(told.size() == 2, "one stall warning and one later fault warning");
        if (!told.empty()) {
            check(told[0].find("after a frame of 200 ms that owed ") != std::string::npos, "the stall line names the 200 ms frame and steps owed");
            check(told[0].find(" and took 2 (a stall of this process)") != std::string::npos, "the stall line names the steps taken and the stall");
            check(told[0].find("still does") == std::string::npos, "the ended stall does not say still does");
        }
        if (told.size() >= 2) {
            check(told[1].find("their reconciliation stood for ") != std::string::npos, "the fault line keeps the bare wording");
            check(told[1].find("after a frame of") == std::string::npos && told[1].find("a stall of this process") == std::string::npos,
                  "the fault line does not blame a stall");
            check(told[1].find("still does") == std::string::npos, "the ended fault does not say still does");
        }
    }

    // 2. A clock that falls behind on normal 16.7 ms frames with no prior stall gives the fault wording.
    {
        ClockRig rig(10);
        rig.join(1.0);
        std::vector<std::string> told;
        const auto [before, before_user] = capture(told);

        for (int i = 0; i < 6; ++i) (void)rig.host.server().simulation().run(1);
        (void)rig.run(0.5, 1000.0 / 60);

        core::set_diagnostic_sink(before, before_user);
        std::printf("  clock fault without long frame: %zu warnings%s%s\n", told.size(), told.empty() ? "" : ": ", told.empty() ? "" : told.front().c_str());
        check(told.size() == 1, "one fault warning on normal frames");
        if (!told.empty()) {
            check(told[0].find("their reconciliation stood for ") != std::string::npos, "the fault line states how long reconciliation stood");
            check(told[0].find("after a frame of") == std::string::npos && told[0].find("a stall of this process") == std::string::npos,
                  "a fault on normal frames does not name a stall");
            check(told[0].find("still does") == std::string::npos, "the ended fault does not say still does");
        }
    }
}

// A capped long frame names its full length and owed/taken steps, while a stretch still standing after 1 s keeps the fault wording.
JAGE_TEST(clock, a_stall_that_still_stands_after_a_second_uses_the_fault_wording) {
    struct Hold {
        ClockRig* rig = nullptr;
        std::int64_t ns = 0;
    };
    auto add_hold = [](ClockRig& rig, Hold& hold) {
        hold.rig = &rig;
        jage::sim::System sys;
        sys.name = "clock.test.hold";
        sys.subsystem = "net";
        sys.group = jage::sim::Group::Simulation;
        sys.user = &hold;
        sys.main = [](ecs::World&, const jage::sim::Tick&, void* user) {
            Hold& h = *static_cast<Hold*>(user);
            if (h.ns <= 0) return;
            const std::int64_t wait = h.ns;
            h.ns = 0;
            h.rig->wait_until(h.rig->now + wait);
        };
        (void)rig.client().simulation().add(std::move(sys));
    };
    auto capture = [](std::vector<std::string>& out) {
        void* before_user = nullptr;
        const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
        core::set_diagnostic_sink(
            [](const core::Diagnostic& d, void* user) {
                if (d.severity == core::Severity::Warning && d.message.find("not ahead") != std::string_view::npos)
                    static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
            },
            &out);
        return std::pair{before, before_user};
    };

    // 1. A 170 ms frame beyond the 4-step cap names 150 ms and the 4 steps taken even when its own step takes 120 ms.
    {
        ClockRig rig(10);
        rig.join(1.0);
        Hold hold;
        add_hold(rig, hold);
        std::vector<std::string> told;
        const auto [before, before_user] = capture(told);

        hold.ns = 120'000'000;
        const Frame capped = rig.frame(170);
        rig.last_client = rig.now;
        (void)rig.run(0.5, 1000.0 / 60);

        core::set_diagnostic_sink(before, before_user);
        std::printf("  170 ms capped frame (%llu steps): %zu warnings%s%s\n", static_cast<unsigned long long>(capped.steps), told.size(),
                    told.empty() ? "" : ": ", told.empty() ? "" : told.front().c_str());
        check(capped.steps == 4, "the 170 ms frame hit the 4-step cap");
        check(told.size() == 1, "one stall warning");
        if (!told.empty()) {
            check(told[0].find("after a frame of 170 ms that owed 5 steps and took 4 (a stall of this process)") != std::string::npos,
                  "the stall line names the 170 ms frame, 5 owed and 4 taken");
        }
    }

    // 2. A stretch started by a 200 ms held step that still stands after 1 s uses the fault wording and emits nothing more when it ends.
    {
        ClockRig rig(10);
        rig.join(1.0);
        Hold hold;
        add_hold(rig, hold);
        std::vector<std::string> told;
        const auto [before, before_user] = capture(told);

        hold.ns = 200'000'000;
        (void)rig.frame(80);
        for (int i = 0; i < 5; ++i) {
            rig.wait_until(rig.now + 250'000'000);
            (void)rig.client().simulation().run(1);
        }
        rig.last_client = rig.now;
        (void)rig.run(0.5, 1000.0 / 60);

        core::set_diagnostic_sink(before, before_user);
        std::printf("  held step standing past 1 s: %zu warnings%s%s\n", told.size(), told.empty() ? "" : ": ", told.empty() ? "" : told.front().c_str());
        check(told.size() == 1, "one warning for the stretch that stood past 1 s");
        if (!told.empty()) {
            check(told[0].find("and still does") != std::string::npos, "a stretch standing past 1 s says and still does");
            check(told[0].find("after a frame of") == std::string::npos && told[0].find("a stall of this process") == std::string::npos,
                  "a stretch standing past 1 s does not blame a stall");
        }
    }
}
