// Sparse ghosts at the game's numbers: the send rate a game sets at run time, the client following the server's cadence.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "internal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/net/simulator.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;

constexpr std::uint64_t ghost_type(std::string_view name) { return core::fnv1a64(name) & ~(1ull << 63); }
const std::uint64_t kBox = ghost_type("sparse.box");

// A server and `clients` clients with the ghost type sparse.box; each client goes in game at once.
LocalHostOptions box_host(std::int64_t& now, std::uint32_t clients = 1) {
    LocalHostOptions o;
    o.clients = clients;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        const ecs::Entity box = s.world().create<scene::Transform>();
        const GhostConfig config{.name = "sparse.box"};
        if (ServerReplication* r = s.server()) (void)r->register_prefab(box, config);
        if (ClientReplication* c = s.client()) {
            (void)c->register_prefab(box, config);
            if (const ecs::Entity conn = c->connection(); s.world().alive(conn)) s.world().add(conn, ecs::type_id<NetInGame>());
        }
    };
    return o;
}

void run(LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += kFrame;
        host.update(now);
    }
}

ecs::Entity singleton_of(ecs::World& w, ecs::TypeId type) {
    ecs::Entity found{};
    ecs::Query q(w, ecs::QueryDesc{{type}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        if (v.count != 0) found = v.entities()[0];
    });
    return found;
}

NetSendSettings& send_settings(LocalHost& host) {
    ecs::World& sw = host.server().world();
    return *sw.get<NetSendSettings>(singleton_of(sw, ecs::type_id<NetSendSettings>()));
}
NetTickRate& tick_rate(Session& s) { return *s.world().get<NetTickRate>(singleton_of(s.world(), ecs::type_id<NetTickRate>())); }
std::uint32_t confirmed(Session& s) { return s.world().get_read<NetTime>(singleton_of(s.world(), ecs::type_id<NetTime>()))->confirmed_tick.value; }

// The client's view of a server ghost.
GhostInfo client_view(LocalHost& host, std::size_t client, ecs::Entity server_ghost) {
    ClientReplication& c = *host.client(client).client();
    return c.ghost_info(c.ghost_entity(host.server().server()->ghost_info(server_ghost).id));
}

struct Warnings {
    std::vector<std::string> lines;
};
void keep_warnings(const core::Diagnostic& d, void* user) {
    if (d.severity == core::Severity::Warning && d.subsystem == "replication") static_cast<Warnings*>(user)->lines.emplace_back(d.message);
}

}  // namespace

// The sea zone at the game's numbers: 15 snapshots a second written with the clients connected, rings 512 m every 6 and 1000 m every
// 15 ticks, interest to 20 km with 64 m of hysteresis.
JAGE_TEST(interest, the_sea_zone_sends_each_ring_at_its_rate_and_a_game_master_everything) {
    std::int64_t now = 0;
    LocalHost host(box_host(now, 3));
    ecs::World& sw = host.server().world();
    run(host, now, 1.0);
    NetSendSettings& send = send_settings(host);
    send.send_hz = 15;
    send.ring1_radius = 512;
    send.ring1_interval = 6;
    send.ring2_radius = 1000;
    send.ring2_interval = 15;
    send.enter_radius = 20000;
    send.leave_radius = 20064;
    for (std::size_t i = 0; i < 3; ++i) sw.add(host.server().server()->connection(host.client(i).client()->connection_id()), ecs::type_id<NetFocus>());
    const ecs::Entity master = host.server().server()->connection(host.client(2).client()->connection_id());
    sw.add(master, ecs::type_id<NetSeesAll>());
    ecs::World& own = host.client(1).world();
    own.add(host.client(1).client()->connection(), ecs::type_id<NetSeesAll>());
    std::uint32_t rate_frames = 0;
    for (; rate_frames < 90; ++rate_frames) {
        bool all = tick_rate(host.server()).send_hz == 15;
        for (std::size_t i = 0; i < 3; ++i) all = all && tick_rate(host.client(i)).send_hz == 15;
        if (all) break;
        now += kFrame;
        host.update(now);
    }
    const double delay15 = host.client(0).client()->stats().interpolation_ticks;
    bool three = true;
    for (std::size_t i = 0; i < 3; ++i) three = three && tick_rate(host.client(i)).interpolation_ticks == 3;
    std::printf("  frames from the write until the server and the clients read 15: %u; the delay then %.4f ticks\n", rate_frames, delay15);
    check(rate_frames <= 60, "the server and every client read 15 in NetTickRate.send_hz within one second of the write");
    check(three && std::fabs(delay15 - 3) < 0.01, "the delay is the new interval plus one tick at once: 3");
    const float x[5] = {300, 700, 5000, 20100, 19990};
    ecs::Entity boxes[5];
    for (std::size_t i = 0; i < 5; ++i) {
        boxes[i] = host.server().server()->spawn(kBox);
        sw.get<scene::Transform>(boxes[i])->position = schema::Vec3{x[i], 0, 0};
    }
    bool far_seen = false;
    const auto frames = [&](std::uint32_t n) {
        for (std::uint32_t f = 0; f < n; ++f) {
            now += kFrame;
            host.update(now);
            far_seen = far_seen || client_view(host, 0, boxes[3]).ghost || client_view(host, 1, boxes[3]).ghost;
        }
    };
    frames(30);
    sw.get<scene::Transform>(boxes[4])->position.x = 20030;
    frames(30);
    const std::uint64_t spawns_before = host.client(0).client()->stats().spawns;
    std::uint32_t updates[3][5] = {}, last[3][5] = {};
    for (std::size_t c = 0; c < 3; ++c)
        for (std::size_t i = 0; i < 5; ++i) last[c][i] = client_view(host, c, boxes[i]).newest_tick.value;
    for (std::uint32_t f = 0; f < 180; ++f) {
        for (const ecs::Entity b : boxes) sw.get<scene::Transform>(b)->position.z += 0.01f;
        now += kFrame;
        host.update(now);
        for (std::size_t c = 0; c < 3; ++c)
            for (std::size_t i = 0; i < 5; ++i) {
                const GhostInfo g = client_view(host, c, boxes[i]);
                if (g.ghost && g.newest_tick.value != last[c][i]) ++updates[c][i], last[c][i] = g.newest_tick.value;
            }
        far_seen = far_seen || client_view(host, 0, boxes[3]).ghost || client_view(host, 1, boxes[3]).ghost;
    }
    std::printf("  new states in 90 ticks at 300, 700, 5000 and 20030 m: %u, %u, %u, %u; the game master at 300, 700, 5000, 20100, 20030 m: %u, %u, %u, %u, %u\n", updates[0][0], updates[0][1],
                updates[0][2], updates[0][4], updates[2][0], updates[2][1], updates[2][2], updates[2][3], updates[2][4]);
    check(updates[0][0] >= 44 && updates[0][0] <= 46, "a ship inside the first ring goes with every snapshot");
    check(updates[0][1] >= 14 && updates[0][1] <= 16, "beyond 512 m every 6 ticks");
    check(updates[0][2] >= 5 && updates[0][2] <= 6, "beyond 1000 m every 16 ticks: 15 is no multiple of the send period");
    check(client_view(host, 0, boxes[4]).ghost && host.client(0).client()->stats().spawns == spawns_before, "a member beyond the enter radius stays until the leave radius, spawned once");
    check(!far_seen, "a ghost beyond the enter radius never joins, also for a client that tags its own connection entity");
    bool master_all = true;
    for (std::size_t i = 0; i < 5; ++i) master_all = master_all && updates[2][i] >= 44 && updates[2][i] <= 46;
    check(master_all, "a connection that sees all gets every placed ghost with every snapshot, whatever the radius and the rings");
    sw.remove(master, ecs::type_id<NetSeesAll>());
    frames(30);
    std::printf("  the game master's client after the tag went: 20100 m %s, 20030 m %s, 5000 m %s\n", client_view(host, 2, boxes[3]).ghost ? "held" : "despawned",
                client_view(host, 2, boxes[4]).ghost ? "held" : "despawned", client_view(host, 2, boxes[2]).ghost ? "held" : "despawned");
    check(!client_view(host, 2, boxes[3]).ghost, "without the tag a member beyond the leave radius is despawned on that client");
    check(client_view(host, 2, boxes[4]).ghost && client_view(host, 2, boxes[2]).ghost, "and the members inside it stay");
    // 30 to 5 Hz: the delay is 7 at once
    std::int64_t at = 0;
    LocalHost five(box_host(at));
    run(five, at, 1.0);
    send_settings(five).send_hz = 5;
    for (std::uint32_t f = 0; f < 240 && tick_rate(five.client(0)).send_hz != 5; ++f) five.update(at += kFrame);
    const double delay5 = five.client(0).client()->stats().interpolation_ticks;
    std::printf("  30 to 5 Hz: the client reads %u Hz, the delay then %.4f ticks\n", tick_rate(five.client(0)).send_hz, delay5);
    check(tick_rate(five.client(0)).send_hz == 5 && tick_rate(five.client(0)).interpolation_ticks == 7 && std::fabs(delay5 - 7) < 0.01, "and 7 at 5 Hz");
}

// The priority falloff the seam's distance_priority rests on: in a crowd that fills the snapshot a far ghost waits longer for its turn.
JAGE_TEST(interest, a_crowd_shares_the_snapshot_by_distance_priority) {
    for (const float falloff : {0.002f, 0.02f}) {
        std::int64_t now = 0;
        LocalHost host(box_host(now));
        ecs::World& sw = host.server().world();
        NetSendSettings& send = send_settings(host);
        send.distance_priority = falloff;
        send.snapshot_bytes = 200;
        run(host, now, 0.5);
        sw.add(host.server().server()->connection(host.client(0).client()->connection_id()), ecs::type_id<NetFocus>());
        std::vector<ecs::Entity> boxes;
        for (std::uint32_t i = 0; i < 121; ++i) {
            boxes.push_back(host.server().server()->spawn(kBox));
            double sn = 0, cs = 1;
            core::detmath::sincos(2.399963229728653 * i, sn, cs);
            const double radius = 10.0 * std::sqrt((i + 0.5) / 120.0);
            sw.get<scene::Transform>(boxes.back())->position = i == 120 ? schema::Vec3{450, 0, 0} : schema::Vec3{static_cast<float>(radius * cs), 0, static_cast<float>(radius * sn)};
        }
        run(host, now, 3.0);
        std::vector<std::uint32_t> got(boxes.size(), 0), last(boxes.size(), 0);
        for (std::size_t i = 0; i < boxes.size(); ++i) last[i] = client_view(host, 0, boxes[i]).newest_tick.value;
        const std::uint64_t snapshots0 = host.server().server()->stats().snapshots, updates0 = host.server().server()->stats().updates;
        for (std::uint32_t f = 0; f < 600; ++f) {
            for (const ecs::Entity b : boxes) sw.get<scene::Transform>(b)->position.y += 0.01f;
            now += kFrame;
            host.update(now);
            for (std::size_t i = 0; i < boxes.size(); ++i) {
                const GhostInfo g = client_view(host, 0, boxes[i]);
                if (g.ghost && g.newest_tick.value != last[i]) ++got[i], last[i] = g.newest_tick.value;
            }
        }
        const auto sends = static_cast<double>(host.server().server()->stats().snapshots - snapshots0);
        const double per_send = static_cast<double>(host.server().server()->stats().updates - updates0) / sends;
        double near_gap = 0;
        for (std::size_t i = 0; i < 120; ++i) near_gap += sends / std::max(1u, got[i]);
        near_gap /= 120;
        const double far_gap = sends / std::max(1u, got[120]);
        std::printf("  distance_priority %.3f: %.0f sends, %.1f ghosts a send, mean gap near %.2f, at 450 m %.2f, ratio %.2f\n", static_cast<double>(falloff), sends, per_send, near_gap, far_gap, far_gap / near_gap);
        check(per_send > 25 && per_send < 55, "about a third of the crowd fits a snapshot");
        if (falloff < 0.01f) check(far_gap <= 2.2 * near_gap, "a gentle falloff keeps a far ghost's gap within 2.2 times the near ones'");
        else check(far_gap > 5 * near_gap, "a steep falloff leaves a far ghost more than 5 times as long");
    }
}

// Per-connection ghost priority weights scale a ghost's share on that connection alone without affecting other connections.
JAGE_TEST(interest, a_per_connection_priority_weight_boosts_a_ghost_on_that_connection_alone) {
    std::int64_t now = 0;
    LocalHost host(box_host(now, 2));
    ecs::World& sw = host.server().world();
    NetSendSettings& send = send_settings(host);
    send.distance_priority = 0.02f;
    send.snapshot_bytes = 200;
    run(host, now, 0.5);
    const ecs::Entity connA = host.server().server()->connection(host.client(0).client()->connection_id());
    const ecs::Entity connB = host.server().server()->connection(host.client(1).client()->connection_id());
    sw.add(connA, ecs::type_id<NetFocus>());
    sw.add(connB, ecs::type_id<NetFocus>());
    std::vector<ecs::Entity> boxes;
    for (std::uint32_t i = 0; i < 120; ++i) {
        boxes.push_back(host.server().server()->spawn(kBox));
        double sn = 0, cs = 1;
        core::detmath::sincos(2.0 * 3.141592653589793 * static_cast<double>(i) / 120.0, sn, cs);
        sw.get<scene::Transform>(boxes.back())->position = schema::Vec3{static_cast<float>(10.0 * cs), 0, static_cast<float>(10.0 * sn)};
    }
    run(host, now, 3.0);
    const std::int32_t target_id = host.server().server()->ghost_info(boxes[0]).id;
    sw.add(connA, ecs::type_id<NetConnectionPriority>());
    sw.get<NetConnectionPriority>(connA)->entries.push_back(NetPriorityEntry{target_id, 4.0f});
    std::vector<std::uint32_t> gotA(boxes.size(), 0), lastA(boxes.size(), 0), gotB(boxes.size(), 0), lastB(boxes.size(), 0);
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        lastA[i] = client_view(host, 0, boxes[i]).newest_tick.value;
        lastB[i] = client_view(host, 1, boxes[i]).newest_tick.value;
    }
    for (std::uint32_t f = 0; f < 600; ++f) {
        const float dx = ((f / 2) & 1u) != 0 ? 0.01f : -0.01f;
        for (const ecs::Entity b : boxes) {
            scene::Transform* tr = sw.get<scene::Transform>(b);
            tr->position.x += dx;
            tr->position.y += 0.01f;
            tr->position.z += dx;
        }
        now += kFrame;
        host.update(now);
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            const GhostInfo gA = client_view(host, 0, boxes[i]);
            if (gA.ghost && gA.newest_tick.value != lastA[i]) ++gotA[i], lastA[i] = gA.newest_tick.value;
            const GhostInfo gB = client_view(host, 1, boxes[i]);
            if (gB.ghost && gB.newest_tick.value != lastB[i]) ++gotB[i], lastB[i] = gB.newest_tick.value;
        }
    }
    double meanA = 0, meanB = 0;
    for (std::size_t i = 1; i < boxes.size(); ++i) {
        meanA += static_cast<double>(gotA[i]);
        meanB += static_cast<double>(gotB[i]);
    }
    meanA /= static_cast<double>(boxes.size() - 1);
    meanB /= static_cast<double>(boxes.size() - 1);
    const double ratioA = static_cast<double>(gotA[0]) / std::max(1.0, meanA);
    const double ratioB = static_cast<double>(gotB[0]) / std::max(1.0, meanB);
    std::printf("  pair weight 4: connA target %u vs neighbours %.1f (%.2fx); connB target %u vs neighbours %.1f (%.2fx)\n",
                gotA[0], meanA, ratioA, gotB[0], meanB, ratioB);
    check(ratioA >= 3.0 && ratioA <= 5.0, "pair weight 4 gives about 4 times the states of neighbours on connection A");
    check(ratioB >= 0.8 && ratioB <= 1.25, "connection B sees the same rate as its neighbours");
}

// owned_priority scales a connection's own ghost under a binding cap and leaves it at every send when the cap does not bind.
JAGE_TEST(interest, owned_priority_scales_a_connections_own_ghost_under_the_cap_only) {
    std::int64_t now = 0;
    LocalHost host(box_host(now, 1));
    ecs::World& sw = host.server().world();
    NetSendSettings& send = send_settings(host);
    send.distance_priority = 0.02f;
    send.snapshot_bytes = 200;
    send.owned_priority = 0.25f;
    run(host, now, 0.5);
    const std::int32_t conn_id = host.client(0).client()->connection_id();
    const ecs::Entity conn = host.server().server()->connection(conn_id);
    sw.add(conn, ecs::type_id<NetFocus>());
    std::vector<ecs::Entity> boxes;
    for (std::uint32_t i = 0; i < 120; ++i) {
        boxes.push_back(host.server().server()->spawn(kBox, i == 0 ? conn_id : 0));
        sw.get<scene::Transform>(boxes.back())->position = schema::Vec3{0, 0, 0};
    }
    run(host, now, 3.0);
    std::vector<std::uint32_t> got(boxes.size(), 0), last(boxes.size(), 0);
    for (std::size_t i = 0; i < boxes.size(); ++i) last[i] = client_view(host, 0, boxes[i]).newest_tick.value;
    for (std::uint32_t f = 0; f < 600; ++f) {
        const float dx = ((f / 2) & 1u) != 0 ? 0.01f : -0.01f;
        for (const ecs::Entity b : boxes) {
            scene::Transform* tr = sw.get<scene::Transform>(b);
            tr->position.x += dx;
            tr->position.y += 0.01f;
            tr->position.z += dx;
        }
        now += kFrame;
        host.update(now);
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            const GhostInfo g = client_view(host, 0, boxes[i]);
            if (g.ghost && g.newest_tick.value != last[i]) ++got[i], last[i] = g.newest_tick.value;
        }
    }
    double mean_other = 0;
    for (std::size_t i = 1; i < boxes.size(); ++i) mean_other += static_cast<double>(got[i]);
    mean_other /= static_cast<double>(boxes.size() - 1);
    const double capped_ratio = static_cast<double>(got[0]) / std::max(1.0, mean_other);
    const double neighbour_ratio = static_cast<double>(got[0]) / std::max(1.0, static_cast<double>(got[1]));
    // Uncapped phase: keep 10 boxes under 1150 bytes so every ghost fits every snapshot.
    for (std::size_t i = 10; i < boxes.size(); ++i) sw.destroy(boxes[i]);
    boxes.resize(10);
    send.snapshot_bytes = 1150;
    run(host, now, 1.0);
    std::uint32_t owned_uncapped = 0, last_owned = client_view(host, 0, boxes[0]).newest_tick.value;
    const std::uint64_t snaps0 = host.server().server()->stats().snapshots;
    for (std::uint32_t f = 0; f < 120; ++f) {
        for (const ecs::Entity b : boxes) sw.get<scene::Transform>(b)->position.y += 0.01f;
        now += kFrame;
        host.update(now);
        const GhostInfo g = client_view(host, 0, boxes[0]);
        if (g.ghost && g.newest_tick.value != last_owned) ++owned_uncapped, last_owned = g.newest_tick.value;
    }
    const std::uint64_t sends_uncapped = host.server().server()->stats().snapshots - snaps0;
    std::printf("  owned_priority 0.25 capped: own %u vs neighbour %u (%.2fx, mean %.1f -> %.2fx); uncapped: %u / %llu sends\n",
                got[0], got[1], neighbour_ratio, mean_other, capped_ratio, owned_uncapped, static_cast<unsigned long long>(sends_uncapped));
    check(capped_ratio >= 0.18 && capped_ratio <= 0.35,
          "owned_priority 0.25 sends the owned ghost about a quarter as often under the cap");
    check(owned_uncapped + 2 >= sends_uncapped, "and at every send when the cap does not bind");
}

// Bug: settings written without owned_priority starved the own body, and an infinite importance times a weight of 0 is no number to sort by.
JAGE_TEST(interest, an_unset_owned_priority_counts_as_1_and_a_weight_of_0_holds_against_any_importance) {
    std::int64_t now = 0;
    LocalHost host(box_host(now, 1));
    ecs::World& sw = host.server().world();
    NetSendSettings& send = send_settings(host);
    send.distance_priority = 0.02f;
    send.snapshot_bytes = 200;
    send.owned_priority = 0;
    run(host, now, 0.5);
    const std::int32_t conn_id = host.client(0).client()->connection_id();
    const ecs::Entity conn = host.server().server()->connection(conn_id);
    sw.add(conn, ecs::type_id<NetFocus>());
    std::vector<ecs::Entity> boxes;
    for (std::uint32_t i = 0; i < 120; ++i) boxes.push_back(host.server().server()->spawn(kBox, i == 0 ? conn_id : 0));
    run(host, now, 3.0);
    sw.add(boxes[1], ecs::type_id<NetImportance>());
    sw.get<NetImportance>(boxes[1])->value = std::numeric_limits<float>::infinity();
    sw.add(conn, ecs::type_id<NetConnectionPriority>());
    sw.get<NetConnectionPriority>(conn)->entries.push_back(NetPriorityEntry{host.server().server()->ghost_info(boxes[1]).id, 0.0f});
    std::vector<std::uint32_t> got(boxes.size(), 0), last(boxes.size(), 0);
    for (std::size_t i = 0; i < boxes.size(); ++i) last[i] = client_view(host, 0, boxes[i]).newest_tick.value;
    for (std::uint32_t f = 0; f < 600; ++f) {
        for (const ecs::Entity b : boxes) {
            scene::Transform* tr = sw.get<scene::Transform>(b);
            tr->position = {tr->position.x + (((f / 2) & 1u) != 0 ? 0.01f : -0.01f), tr->position.y + 0.01f, tr->position.z};
        }
        now += kFrame;
        host.update(now);
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            const GhostInfo g = client_view(host, 0, boxes[i]);
            if (g.ghost && g.newest_tick.value != last[i]) ++got[i], last[i] = g.newest_tick.value;
        }
    }
    double others = 0;
    for (std::size_t i = 2; i < boxes.size(); ++i) others += static_cast<double>(got[i]) / static_cast<double>(boxes.size() - 2);
    std::printf("  owned_priority 0: own %u, weight 0 on infinite importance: %u, neighbours %.1f\n", got[0], got[1], others);
    check(static_cast<double>(got[0]) >= 0.8 * others && static_cast<double>(got[0]) <= 1.25 * others, "the own body goes as often as its neighbours");
    check(got[1] <= 1, "a ghost of weight 0 waits while anything else does, whatever its importance");
}

// A rate that does not divide the simulation rate is kept out with a warning; 0 is the server's own rate, 30 and 60 every tick.
JAGE_TEST(interest, a_send_rate_that_does_not_divide_the_tick_rate_is_kept_out) {
    std::int64_t now = 0;
    LocalHost host(box_host(now));
    run(host, now, 0.5);
    NetSendSettings& send = send_settings(host);
    Warnings warned;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(&keep_warnings, &warned);
    send.send_hz = 15;
    run(host, now, 0.2);
    const std::uint32_t at15 = tick_rate(host.server()).send_hz;
    send.send_hz = 20;
    run(host, now, 0.5);
    const std::uint32_t at20 = tick_rate(host.server()).send_hz;
    const std::uint32_t client20 = tick_rate(host.client(0)).send_hz;
    const std::size_t warnings20 = warned.lines.size();
    send.send_hz = 0;
    run(host, now, 0.5);
    const std::uint32_t at0 = tick_rate(host.server()).send_hz;
    send.send_hz = 30;
    run(host, now, 0.2);
    const std::uint32_t at30 = tick_rate(host.server()).send_hz;
    send.send_hz = 60;
    run(host, now, 0.2);
    const std::uint32_t at60 = tick_rate(host.server()).send_hz;
    core::set_diagnostic_sink(before, before_user);
    std::printf("  applied at 15, 20, 0, 30, 60: %u %u %u %u %u; the client at 20: %u; warnings: %zu\n", at15, at20, at0, at30, at60, client20, warned.lines.size());
    for (const std::string& line : warned.lines) std::printf("  warning: %s\n", line.c_str());
    check(at15 == 15 && at20 == 15 && client20 == 15, "20 does not divide 30: the rate stays 15 on the server and its client");
    check(warnings20 == 1 && warned.lines.size() == 1 && warned.lines[0] == "send_hz 20 does not divide the simulation rate 30: the rate stays 15", "one warning for the written value");
    check(at0 == 30, "0 is the server's own rate");
    check(at30 == 30 && at60 == 30, "the simulation rate and above send every tick");
    LocalHostOptions o = box_host(now);
    o.server.send_hz = 20;
    warned.lines.clear();
    core::set_diagnostic_sink(&keep_warnings, &warned);
    LocalHost constructed(o);
    core::set_diagnostic_sink(before, before_user);
    check(tick_rate(constructed.server()).send_hz == 30 && warned.lines.size() == 1, "at construction such a rate sends every tick, as before, and warns");
    // a game that writes 7 and 15 by turns every tick: one warning for 7
    warned.lines.clear();
    core::set_diagnostic_sink(&keep_warnings, &warned);
    for (std::uint32_t f = 0; f < 60; ++f) {
        send.send_hz = f % 4 < 2 ? 7 : 15;
        host.update(now += kFrame);
    }
    const std::size_t alternating = warned.lines.size();
    // 2 Hz: a send interval of 15 ticks, above the client's max_interpolation_ticks of 12
    warned.lines.clear();
    send.send_hz = 2;
    run(host, now, 6.0);
    core::set_diagnostic_sink(before, before_user);
    std::size_t above = 0;
    for (const std::string& line : warned.lines) above += line.find("max_interpolation_ticks") != std::string::npos ? 1 : 0;
    std::printf("  warnings for 7 and 15 by turns over 60 frames: %zu; at 2 Hz the client reads %u Hz, delay %u ticks, %zu warning: %s\n", alternating, tick_rate(host.client(0)).send_hz,
                tick_rate(host.client(0)).interpolation_ticks, above, warned.lines.empty() ? "" : warned.lines.back().c_str());
    check(alternating == 1, "a rejected value warns once, however often it is written again");
    check(tick_rate(host.client(0)).send_hz == 2 && tick_rate(host.client(0)).interpolation_ticks == 12 && above == 1, "an interval above the delay's bound warns once when it is applied");
    LocalHostOptions slow = box_host(now);
    slow.server.send_hz = 2;
    warned.lines.clear();
    core::set_diagnostic_sink(&keep_warnings, &warned);
    LocalHost welcomed(slow);
    run(welcomed, now, 0.5);
    core::set_diagnostic_sink(before, before_user);
    above = 0;
    for (const std::string& line : warned.lines) above += line.find("max_interpolation_ticks") != std::string::npos ? 1 : 0;
    check(above == 1, "and at the welcome of a server that sends at such a rate");
}

// 30 to 15, 10, 6 and back to 15 snapshots a second at run time, at five phases of the writes: every snapshot distance is the old or the
// new period, both clients get the same snapshot ticks, and no client reads a third rate.
JAGE_TEST(interest, a_rate_change_keeps_every_snapshot_distance_to_the_old_or_the_new_period) {
    const std::uint32_t rates[4] = {15, 10, 6, 15};
    std::uint32_t bad = 0, third = 0, apart = 0, kept_old = 0, late = 0;
    for (std::uint32_t shift = 0; shift < 5; ++shift) {
        std::int64_t now = 0;
        LocalHost host(box_host(now, 2));
        ecs::World& sw = host.server().world();
        const ecs::Entity box = host.server().server()->spawn(kBox);
        run(host, now, 1.0);
        for (std::uint32_t f = 0; f < 2 * shift; ++f) host.update(now += kFrame);
        std::vector<std::uint32_t> ticks[2], seen[2];
        for (std::size_t c = 0; c < 2; ++c) {
            ticks[c].push_back(confirmed(host.client(c)));
            seen[c].push_back(tick_rate(host.client(c)).send_hz);
        }
        std::uint32_t old_period = 1;
        for (std::size_t r = 0; r < 4; ++r) {
            send_settings(host).send_hz = rates[r];
            const std::uint32_t written = host.server().server()->tick().value;
            const std::uint32_t period = 30 / rates[r];
            bool new_seen = false;
            for (std::uint32_t f = 0; f < 150 + 6 * r + shift; ++f) {
                sw.get<scene::Transform>(box)->position.x += 0.01f;
                host.update(now += kFrame);
                for (std::size_t c = 0; c < 2; ++c) {
                    const std::uint32_t t = confirmed(host.client(c));
                    if (t != ticks[c].back()) {
                        const std::uint32_t d = t - ticks[c].back();
                        ticks[c].push_back(t);
                        if (c == 0 && d == period) new_seen = true;
                        else if (c == 0 && (d != old_period || new_seen)) {
                            ++bad;
                            std::printf("  shift %u, %u to %u Hz: a distance of %u ticks\n", shift, 30 / old_period, rates[r], d);
                        } else if (c == 0 && period < old_period) ++kept_old;
                        // a lowered rate counts from the last send: no send after the write keeps the old interval
                        else if (c == 0 && static_cast<std::int32_t>(t - written) > 0) ++late;
                    }
                    if (tick_rate(host.client(c)).send_hz != seen[c].back()) seen[c].push_back(tick_rate(host.client(c)).send_hz);
                }
            }
            old_period = period;
        }
        apart += ticks[0] != ticks[1] ? 1 : 0;
        for (std::size_t c = 0; c < 2; ++c) third += seen[c] != std::vector<std::uint32_t>{30, 15, 10, 6, 15} ? 1 : 0;
    }
    std::printf("  distances neither the old nor the new period: %u; clients with another rate sequence: %u; runs where the clients' snapshot ticks differ: %u; "
                "old intervals finished at a raised rate: %u, sent after the write at a lowered one: %u\n", bad, third, apart, kept_old, late);
    check(bad == 0, "every distance is the old period until the new one shows, then the new one");
    check(third == 0, "every client reads 30, 15, 10, 6, 15 and nothing between");
    check(apart == 0, "every connection gets its snapshots on the same ticks");
    check(late == 0, "a lowered rate's first send after the write is one new period after the last");
}

// 30 to 5 Hz with a ghost drawn: in the frame the client reads the rate the delay is set to 7 ticks and the timeline steps back by that change.
JAGE_TEST(interest, a_lowered_send_rate_steps_the_remote_timeline_back_by_the_change_of_the_delay) {
    std::int64_t now = 0;
    LocalHostOptions o = box_host(now);
    o.client.draw_between_steps = false;  // the view of the step itself: a drawn frame's eases towards it
    LocalHost host(o);
    (void)host.server().server()->spawn(kBox);
    run(host, now, 1.0);
    const auto shown = [&] {
        const NetTime& t = *host.client(0).world().get_read<NetTime>(singleton_of(host.client(0).world(), ecs::type_id<NetTime>()));
        return t.interpolation_tick.value == 0 ? 0.0 : static_cast<double>(t.interpolation_tick.value) - 1 + static_cast<double>(t.interpolation_fraction);
    };
    send_settings(host).send_hz = 5;
    const ClientStats& stats = host.client(0).client()->stats();
    double before = stats.interpolation_timeline, after = before, delay_before = 0;
    for (std::uint32_t f = 0; f < 240 && tick_rate(host.client(0)).send_hz != 5; ++f) {
        before = stats.interpolation_timeline;
        delay_before = stats.interpolation_ticks;
        host.update(now += kFrame);
        after = stats.interpolation_timeline;
    }
    const double grew = stats.interpolation_ticks - delay_before, back = before - after;
    std::printf("  30 to 5 Hz: the delay from %.3f to %.3f ticks in the frame that reads the rate, the timeline from %.3f to %.3f (view %.3f)\n",
                delay_before, stats.interpolation_ticks, before, after, shown());
    check(tick_rate(host.client(0)).send_hz == 5 && std::fabs(stats.interpolation_ticks - 7) < 0.01, "the client reads 5 Hz and a delay of 7 ticks");
    check(grew > 2 && back >= grew - 1.01 && back <= grew + 0.01, "the timeline steps back by what the delay grew, less the step's own tick");
    check(std::fabs(shown() - after) < 1e-4, "the published view matches the stepped timeline once below the newest snapshot");
}

// A hosting world restored to an earlier step (`Simulation::restore`) sends again within one period, not once the tick passed the
// last send.
JAGE_TEST(interest, a_server_restored_to_an_earlier_step_sends_within_one_period) {
    std::int64_t now = 0;
    LocalHostOptions o = box_host(now);
    o.server.send_hz = 15;
    LocalHost host(o);
    (void)host.server().server()->spawn(kBox);
    run(host, now, 1.0);
    sim::Simulation& sim = host.server().simulation();
    const sim::TimeState earlier = sim.state();
    run(host, now, 2.0);
    std::string error;
    const bool restored = sim.restore(earlier, error);
    const ServerStats& ss = host.server().server()->stats();
    const std::uint64_t snapshots = ss.snapshots;
    std::uint32_t after = 0;
    for (std::uint32_t f = 0; f < 240 && ss.snapshots == snapshots; ++f) host.update(now += kFrame);
    if (ss.snapshots != snapshots) after = host.server().server()->tick().value - static_cast<std::uint32_t>(earlier.step);
    std::printf("  restored 60 ticks back: the first snapshot %u ticks after the restored step\n", after);
    check(restored && after >= 1 && after <= 2, "a snapshot goes out within one period of the restored step");
}

// Every tick sends behind 50 percent loss both ways: a run of eight distances above one tick reads as a lowered rate only when all
// are multiples of the smallest, so at most one run in four does.
JAGE_TEST(interest, heavy_loss_at_every_tick_sends_seldom_reads_a_lowered_rate) {
    std::int64_t now = 0;
    LocalHost host(box_host(now));
    ecs::World& sw = host.server().world();
    const ecs::Entity box = host.server().server()->spawn(kBox);
    run(host, now, 1.0);
    net::SimProfile lossy{};
    lossy.loss = 0.5;
    (void)host.set_profile(0, lossy, lossy);
    std::uint32_t last = confirmed(host.client(0)), above[8] = {}, runs = 0, changes = 0, snapshots = 0, next = 0;
    std::uint32_t rate = tick_rate(host.client(0)).send_hz;
    for (std::uint32_t f = 0; f < 60 * 600; ++f) {
        sw.get<scene::Transform>(box)->position.x += 0.01f;
        host.update(now += kFrame);
        const std::uint32_t t = confirmed(host.client(0));
        if (t != last) {
            above[next] = t - last > 1 ? 1 : 0;
            next = (next + 1) % 8;
            last = t;
            ++snapshots;
            std::uint32_t n = 0;
            for (const std::uint32_t a : above) n += a;
            runs += n == 8 ? 1 : 0;
        }
        if (tick_rate(host.client(0)).send_hz != rate) {
            changes += tick_rate(host.client(0)).send_hz < rate ? 1 : 0;
            rate = tick_rate(host.client(0)).send_hz;
        }
    }
    std::printf("  600 s: %u snapshots arrived, %u of them ended eight distances above one tick; the client read a lowered rate %u times\n", snapshots, runs, changes);
    check(host.client(0).world().get_read<NetConnection>(host.client(0).client()->connection())->state == NetLinkState::Connected && snapshots > 1000, "the connection held");
    check(runs >= 20, "the loss made such runs");
    check(changes * 4 <= runs, "at most one in four read as a lowered rate");
}

// A client of a server at 15 Hz has its delay of 3 ticks from its first snapshots, so a ghost without extrapolation never holds.
JAGE_TEST(interest, a_client_of_a_slower_server_has_its_delay_from_the_first_snapshots) {
    for (const std::uint32_t rate : {15u, 30u}) {
        std::int64_t now = 0;
        LocalHostOptions o = box_host(now);
        o.server.send_hz = rate;
        LocalHost host(o);
        ecs::World& sw = host.server().world();
        const ecs::Entity box = host.server().server()->spawn(kBox);
        ClientReplication& client = *host.client(0).client();
        ecs::World& cw = host.client(0).world();
        const std::uint32_t want = rate == 15 ? 3 : 2;
        std::uint64_t first_at = 0, reached_at = 0, held = 0, steps = 0;
        std::uint64_t last_step = host.client(0).simulation().step();
        float last_x = 0;
        for (std::uint32_t f = 0; f < 240; ++f) {
            sw.get<scene::Transform>(box)->position.x += 0.01f;
            now += kFrame;
            host.update(now);
            const std::uint64_t snapshots = client.stats().snapshots;
            if (snapshots == 0) continue;
            if (first_at == 0) first_at = snapshots;
            if (reached_at == 0 && tick_rate(host.client(0)).interpolation_ticks == want) reached_at = snapshots;
            const ecs::Entity ghost = client.ghost_entity(host.server().server()->ghost_info(box).id);
            const std::uint64_t step = host.client(0).simulation().step();
            if (!cw.alive(ghost) || step == last_step) continue;
            last_step = step;
            const float x_now = cw.get_read<scene::Transform>(ghost)->position.x;
            if (snapshots >= first_at + 4) {
                ++steps;
                if (x_now == last_x) ++held;
            }
            last_x = x_now;
        }
        std::printf("  %u Hz: interpolation_ticks %u from snapshot %llu (the first is %llu); steps held %llu of %llu\n", rate, want, static_cast<unsigned long long>(reached_at),
                    static_cast<unsigned long long>(first_at), static_cast<unsigned long long>(held), static_cast<unsigned long long>(steps));
        check(reached_at != 0 && reached_at <= first_at + (rate == 15 ? 4 : 0), "the delay is the target within 4 snapshots of the first, at the simulation rate from the first");
        check(steps > 100 && held == 0, "a ghost without extrapolation moves in every step after them");
    }
}

namespace {

const std::uint64_t kShip = ghost_type("sparse.ship");
constexpr float kSpeed = 27.5f;  // 10 knots on the sea of the coast game

// A server at 15 snapshots a second and one client with the types sparse.box and sparse.ship, the ship's prefab carrying NetExtrapolation.
LocalHostOptions ship_host(std::int64_t& now, std::string_view profile = "none") {
    LocalHostOptions o = box_host(now);
    o.profile = std::string(profile);
    o.server.send_hz = 15;
    o.setup = [](Session& s) {
        const ecs::Entity box = s.world().create<scene::Transform>();
        const ecs::Entity ship = s.world().create<scene::Transform, NetExtrapolation>();
        s.world().get<NetExtrapolation>(ship)->max_ticks = 20;
        const GhostConfig boxes{.name = "sparse.box"}, ships{.name = "sparse.ship"};
        if (ServerReplication* r = s.server()) {
            (void)r->register_prefab(box, boxes);
            (void)r->register_prefab(ship, ships);
        }
        if (ClientReplication* c = s.client()) {
            (void)c->register_prefab(box, boxes);
            (void)c->register_prefab(ship, ships);
            if (const ecs::Entity conn = c->connection(); s.world().alive(conn)) s.world().add(conn, ecs::type_id<NetInGame>());
        }
    };
    return o;
}

// The game's rings and interest, and a focus on the client's connection once it is connected.
void sea_rings(LocalHost& host, std::int64_t& now) {
    for (std::uint32_t f = 0; f < 600 && host.client(0).client()->connection_id() == 0; ++f) host.update(now += kFrame);
    NetSendSettings& send = send_settings(host);
    send.ring1_radius = 512;
    send.ring1_interval = 6;
    send.ring2_radius = 1000;
    send.ring2_interval = 15;
    send.enter_radius = 20000;
    send.leave_radius = 20064;
    ecs::World& sw = host.server().world();
    const ecs::Entity conn = host.server().server()->connection(host.client(0).client()->connection_id());
    sw.add(conn, ecs::type_id<NetFocus>());
}
// Moves the client connection's focus along z; the entity moves between chunks as it goes in game, so it is looked up each time.
void move_focus(LocalHost& host, float dz) {
    ecs::World& sw = host.server().world();
    if (NetFocus* f = sw.get<NetFocus>(host.server().server()->connection(host.client(0).client()->connection_id()))) f->position.z += static_cast<double>(dz);
}

// The pose the client draws of a server ghost after the update (the correction fade included), false while it has none.
bool drawn(LocalHost& host, ecs::Entity server_ghost, scene::Transform& out) {
    ClientReplication& c = *host.client(0).client();
    const ecs::Entity e = c.ghost_entity(host.server().server()->ghost_info(server_ghost).id);
    const scene::Transform* t = host.client(0).world().alive(e) ? host.client(0).world().get_read<scene::Transform>(e) : nullptr;
    if (t == nullptr) return false;
    out = *t;
    return true;
}

double distance(const schema::Vec3& a, const schema::Vec3& b) {
    const double x = static_cast<double>(a.x) - static_cast<double>(b.x), y = static_cast<double>(a.y) - static_cast<double>(b.y), z = static_cast<double>(a.z) - static_cast<double>(b.z);
    return std::sqrt(x * x + y * y + z * z);
}

double degrees_between(const schema::Quat& a, const schema::Quat& b) {
    const double dot = std::fabs(static_cast<double>(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w));
    return 2.0 * std::acos(std::min(1.0, dot)) * 57.29577951308232;
}

// The client's link loses every datagram from now on, both ways.
void cut_link(LocalHost& host) {
    net::SimProfile lost;
    lost.loss = 1;
    (void)host.set_profile(0, lost, lost);
}

// One frame; true when the client took a step in it.
bool frame(LocalHost& host, std::int64_t& now) {
    const std::uint64_t before = host.client(0).simulation().step();
    now += kFrame;
    host.update(now);
    return host.client(0).simulation().step() != before;
}

}  // namespace

// Ships on one straight course at 27.5 m/s: the 700 m and 5000 m ones, sent every 6 and 16 ticks, are drawn where the 300 m one is;
// the same far ship without the component holds between its states and jumps each whole gap, as before.
JAGE_TEST(smoothing, a_sparse_ghost_is_drawn_where_an_every_send_ghost_on_its_course_is) {
    std::int64_t now = 0;
    LocalHost host(ship_host(now));
    sea_rings(host, now);
    ecs::World& sw = host.server().world();
    const float x[4] = {300, 700, 5000, -5000};
    ecs::Entity ships[4];
    for (std::size_t i = 0; i < 4; ++i) {
        ships[i] = host.server().server()->spawn(i == 3 ? kBox : kShip);
        sw.get<scene::Transform>(ships[i])->position = schema::Vec3{x[i], 0, 0};
    }
    run(host, now, 1.0);
    double err[2] = {}, step_min = 1e9, step_max = 0, plain_between = 0;
    std::uint64_t compared = 0, plain_jumps = 0;
    scene::Transform last[4]{};
    bool have_last = false;
    for (std::uint32_t f = 0; f < 1200; ++f) {
        for (const ecs::Entity s : ships) sw.get<scene::Transform>(s)->position.z += kSpeed / 60;
        move_focus(host, kSpeed / 60);
        if (!frame(host, now)) continue;
        scene::Transform d[4];
        bool all = true;
        for (std::size_t i = 0; i < 4; ++i) all = all && drawn(host, ships[i], d[i]);
        if (!all) continue;
        if (f >= 120 && have_last) {
            err[0] = std::max(err[0], static_cast<double>(std::fabs(d[1].position.z - d[0].position.z)));
            err[1] = std::max(err[1], static_cast<double>(std::fabs(d[2].position.z - d[0].position.z)));
            for (std::size_t i = 0; i < 3; ++i) {
                const double moved = static_cast<double>(d[i].position.z - last[i].position.z);
                step_min = std::min(step_min, moved);
                step_max = std::max(step_max, moved);
            }
            const double plain = static_cast<double>(d[3].position.z - last[3].position.z);
            if (plain >= 10) ++plain_jumps;
            else plain_between = std::max(plain_between, std::fabs(plain));
            ++compared;
        }
        for (std::size_t i = 0; i < 4; ++i) last[i] = d[i];
        have_last = true;
    }
    const ClientStats& s = host.client(0).client()->stats();
    std::printf("  %llu steps: 700 m within %.4f m and 5000 m within %.4f m of the 300 m ship; a step moved %.3f to %.3f m; the far ship without the component jumped %llu times, else moved %.4f m\n",
                static_cast<unsigned long long>(compared), err[0], err[1], step_min, step_max, static_cast<unsigned long long>(plain_jumps), plain_between);
    std::printf("  extrapolated steps %llu, at most %.2f ticks run on\n", static_cast<unsigned long long>(s.extrapolated), s.extrapolated_ticks_max);
    // the cost of the codec's run on against its interpolation, one Transform image (wall time, printed only)
    const Program* p = replicated_program(ecs::type_id<scene::Transform>());
    if (p != nullptr) {
        scene::Transform ta{}, tb{};
        tb.position = schema::Vec3{0, 0, 14.67f};
        std::vector<std::uint8_t> ia, ib, io;
        capture(*p, &ta, ia);
        capture(*p, &tb, ib);
        constexpr int kRuns = 100000;
        const std::int64_t t0 = platform::monotonic_ns();
        for (int i = 0; i < kRuns; ++i) extrapolate(*p, ia.data(), ib.data(), 1.8f, io);
        const std::int64_t t1 = platform::monotonic_ns();
        for (int i = 0; i < kRuns; ++i) interpolate(*p, ia.data(), ib.data(), 0.6f, 10, io);
        const std::int64_t t2 = platform::monotonic_ns();
        std::printf("  ns per Transform image run on %.1f, interpolated %.1f (wall time, mini)\n", static_cast<double>(t1 - t0) / kRuns, static_cast<double>(t2 - t1) / kRuns);
    }
    check(compared > 500, "the steps were compared");
    check(err[0] <= 0.05 && err[1] <= 0.05, "the sparse ships are drawn within 0.05 m of the every-send ship on their course");
    check(step_min >= 0.45 && step_max <= 1.40, "every ship moves in every step, 0.92 m a tick");
    check(plain_jumps > 20 && plain_between == 0, "the far ship without the component holds and jumps each whole gap, as before");
    check(s.extrapolated > 0 && s.extrapolated_ticks_max > 10, "the far ships ran on");
}

// Ships on circles from their spawn at 27.5 m/s and 10 degrees a second (a war galleon's turn): bounded place and heading errors, no pop.
JAGE_TEST(smoothing, a_turning_sparse_ghost_stays_within_its_error_in_place_and_heading) {
    std::int64_t now = 0;
    LocalHost host(ship_host(now));
    sea_rings(host, now);
    ecs::World& sw = host.server().world();
    const double turn = 10.0 * 3.141592653589793 / 180, radius = static_cast<double>(kSpeed) / turn;
    const float centre[3] = {300, 700, 5000};
    ecs::Entity ships[3];
    for (std::size_t i = 0; i < 3; ++i) ships[i] = host.server().server()->spawn(kShip);
    const auto place = [&](double t) {
        double sn = 0, cs = 1, hs = 0, hc = 1;
        core::detmath::sincos(turn * t, sn, cs);
        core::detmath::sincos(-turn * t / 2, hs, hc);
        for (std::size_t i = 0; i < 3; ++i) {
            scene::Transform& tr = *sw.get<scene::Transform>(ships[i]);
            tr.position = schema::Vec3{centre[i] + static_cast<float>(radius * cs), 0, static_cast<float>(radius * sn)};
            tr.rotation = schema::Quat{0, static_cast<float>(hs), 0, static_cast<float>(hc)};
        }
    };
    double t = 0;
    place(t);
    double place_err[2] = {}, heading_err[2] = {}, pop = 0;
    double last_gap = -1;
    for (std::uint32_t f = 0; f < 1260; ++f) {
        t += 1.0 / 60;
        place(t);
        if (!frame(host, now) || f < 180) continue;
        scene::Transform d[3];
        if (!drawn(host, ships[0], d[0]) || !drawn(host, ships[1], d[1]) || !drawn(host, ships[2], d[2])) continue;
        for (std::size_t i = 1; i < 3; ++i) {
            const schema::Vec3 rel{d[i].position.x - centre[i], d[i].position.y, d[i].position.z};
            const schema::Vec3 every{d[0].position.x - centre[0], d[0].position.y, d[0].position.z};
            place_err[i - 1] = std::max(place_err[i - 1], distance(rel, every));
            heading_err[i - 1] = std::max(heading_err[i - 1], degrees_between(d[i].rotation, d[0].rotation));
        }
        const double gap = distance(schema::Vec3{d[2].position.x - centre[2], d[2].position.y, d[2].position.z}, schema::Vec3{d[0].position.x - centre[0], d[0].position.y, d[0].position.z});
        if (last_gap >= 0) pop = std::max(pop, std::fabs(gap - last_gap));
        last_gap = gap;
    }
    const ClientStats& s = host.client(0).client()->stats();
    std::printf("  place error against the 300 m ship: 700 m %.3f m, 5000 m %.3f m; heading 700 m %.3f, 5000 m %.3f degrees; the far gap changed at most %.3f m a step; re-sync at most %.3f m, %llu shown at once\n",
                place_err[0], place_err[1], heading_err[0], heading_err[1], pop, s.resync_max, static_cast<unsigned long long>(s.resync_snaps));
    check(place_err[0] <= 0.15 && place_err[1] <= 1.3, "the place error stays within 0.15 m at 700 m and 1.3 m at 5000 m");
    check(heading_err[0] <= 0.2 && heading_err[1] <= 0.5, "the heading within 0.2 and 0.5 degrees");
    check(pop <= 0.3, "no re-sync pops: the far ship's difference changes by at most 0.3 m between two steps");
    check(s.resync_snaps == 0, "every re-sync fades");
}

// The cap: with no arrival a ship runs on exactly max_ticks of its pace past its newest state and stands there.
JAGE_TEST(smoothing, a_ghost_with_no_arrival_stands_after_its_cap) {
    std::int64_t now = 0;
    LocalHost host(ship_host(now));
    sea_rings(host, now);
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = host.server().server()->spawn(kShip);
    sw.get<scene::Transform>(ship)->position = schema::Vec3{5000, 0, 0};
    std::vector<float> at_tick(1, 0.0f);
    const auto server_frames = [&](std::uint32_t n) {
        for (std::uint32_t f = 0; f < n; ++f) {
            sw.get<scene::Transform>(ship)->position.z += kSpeed / 60;
            move_focus(host, kSpeed / 60);
            (void)frame(host, now);
            const std::uint32_t tick = host.server().server()->tick().value;
            if (at_tick.size() > tick) continue;
            at_tick.resize(tick + 1, at_tick.back());
            at_tick[tick] = sw.get_read<scene::Transform>(ship)->position.z;
        }
    };
    server_frames(300);
    const std::uint32_t newest = host.client(0).client()->ghost_info(host.client(0).client()->ghost_entity(host.server().server()->ghost_info(ship).id)).newest_tick.value;
    double after_cap = 0;
    scene::Transform d{}, stood{};
    for (std::uint32_t f = 0; f < 80; ++f) {
        now += kFrame;
        host.client(0).update(now);
        if (!drawn(host, ship, d)) continue;
        if (f == 40) stood = d;
        if (f > 40) after_cap = std::max(after_cap, static_cast<double>(std::fabs(d.position.z - stood.position.z)));
    }
    const double expected = static_cast<double>(at_tick[newest]) + 20.0 * static_cast<double>(kSpeed) / 30;
    std::printf("  newest state at tick %u, z %.3f; drawn at %.3f, expected %.3f (20 ticks of 0.917 m); moved %.4f m in the last 40 frames\n", newest, static_cast<double>(at_tick[newest]),
                static_cast<double>(d.position.z), expected, after_cap);
    check(std::fabs(static_cast<double>(d.position.z) - expected) <= 0.05, "the ship stands 20 ticks of its pace past its newest state");
    check(after_cap == 0, "and does not move after the cap");
}

// The rest rule: ships at 300 and 5000 m sail and stop dead 30 times each behind d21, and 10 times on a link without delay, where one
// acknowledged state would end the repeats; every stop ends exactly on the stop.
JAGE_TEST(smoothing, a_sparse_ghost_that_stops_stands_on_its_stop_under_loss) {
    for (const std::string_view profile : {std::string_view{"d21"}, std::string_view{"none"}}) {
        const std::uint32_t kStops = profile == "d21" ? 30 : 10;
        std::int64_t now = 0;
        LocalHost host(ship_host(now, profile));
        sea_rings(host, now);
        ecs::World& sw = host.server().world();
        const ecs::Entity ships[2] = {host.server().server()->spawn(kShip), host.server().server()->spawn(kShip)};
        sw.get<scene::Transform>(ships[0])->position = schema::Vec3{300, 0, 0};
        sw.get<scene::Transform>(ships[1])->position = schema::Vec3{5000, 0, 0};
        run(host, now, 2.0);
        constexpr std::uint32_t kCycle = 326, kSail = 166;  // frames: 83 ticks sailing, 80 standing, so each stop meets another send phase
        double past[2] = {}, settle_worst[2] = {}, off_after_settle[2] = {};
        std::uint32_t stops[2] = {}, unsettled[2] = {}, lost_final[2] = {};
        float stop_z[2] = {}, heading[2] = {1, 1};
        bool sailing[2] = {};
        std::uint64_t repeats_at_stop[2] = {}, lost_at_stop[2] = {};
        std::uint32_t received[2] = {}, last_tick[2] = {}, stood_frames[2] = {}, cut_frames = 0;
        net::SimProfile link{}, down_lost{};
        (void)net::sim_profile(profile, link);
        down_lost = link;
        down_lost.loss = 1;
        const ServerStats& ss = host.server().server()->stats();
        for (std::uint32_t f = 0; f < kStops * kCycle + kCycle; ++f) {
            for (std::size_t i = 0; i < 2; ++i) {
                const std::uint32_t phase = (f + static_cast<std::uint32_t>(i) * kCycle / 2) % kCycle;
                const bool sail = phase < kSail && f < kStops * kCycle;
                if (sail) sw.get<scene::Transform>(ships[i])->position.z += heading[i] * kSpeed / 60;
                if (sailing[i] && !sail) {
                    // the stop: count what the rest of the cycle shows
                    stop_z[i] = sw.get_read<scene::Transform>(ships[i])->position.z;
                    ++stops[i];
                    repeats_at_stop[i] = ss.rest_repeats;
                    lost_at_stop[i] = host.link(0)->incoming_stats().lost;
                    received[i] = 0;
                    stood_frames[i] = 0;
                    last_tick[i] = client_view(host, 0, ships[i]).newest_tick.value;
                }
                sailing[i] = sail;
            }
            (void)frame(host, now);
            if (cut_frames != 0 && --cut_frames == 0) (void)host.set_profile(0, link, link);
            for (std::size_t i = 0; i < 2; ++i) {
                if (sailing[i] || stops[i] == 0) continue;
                ++stood_frames[i];
                scene::Transform d{};
                if (!drawn(host, ships[i], d)) continue;
                const GhostInfo g = client_view(host, 0, ships[i]);
                if (g.newest_tick.value != last_tick[i]) {
                    ++received[i];
                    last_tick[i] = g.newest_tick.value;
                    // every third stop the server's datagrams of the next 4 frames are lost: a repeat of the final state with them
                    if (received[i] == 1 && stops[i] % 3 == 0) {
                        (void)host.set_profile(0, link, down_lost);
                        cut_frames = 4;
                    }
                }
                const double off = static_cast<double>((d.position.z - stop_z[i]) * heading[i]);
                past[i] = std::max(past[i], off);
                if (stood_frames[i] >= 120) off_after_settle[i] = std::max(off_after_settle[i], std::fabs(off));
                if (stood_frames[i] == 120 && std::fabs(off) > 0.01) ++unsettled[i];
                if (stood_frames[i] == kCycle - kSail - 1) {
                    // carriers of the final state the server sent (the first and its repeats, this ship alone rests now) against those that arrived
                    const std::uint64_t sent = 1 + ss.rest_repeats - repeats_at_stop[i];
                    if (received[i] < sent && host.link(0)->incoming_stats().lost > lost_at_stop[i]) ++lost_final[i];
                    settle_worst[i] = std::max(settle_worst[i], std::fabs(off));
                    heading[i] = -heading[i];  // back and forth, so the ships keep their rings
                }
            }
        }
        std::printf("  %.*s: stops %u and %u; drawn past the stop at most %.3f m (300 m) and %.3f m (5000 m); after 60 ticks at most %.4f and %.4f m off; stops with a lost final state %u and %u; rest repeats %llu\n",
                    static_cast<int>(profile.size()), profile.data(), stops[0], stops[1], past[0], past[1], off_after_settle[0], off_after_settle[1], lost_final[0], lost_final[1], static_cast<unsigned long long>(ss.rest_repeats));
        check(stops[0] >= kStops && stops[1] >= kStops, "every stop was sailed");
        check(past[0] <= 2.8 && past[1] <= 12.9, "a ship runs on past its stop at most until its final state arrives");
        check(unsettled[0] == 0 && unsettled[1] == 0 && off_after_settle[0] <= 0.01 && off_after_settle[1] <= 0.01, "within 60 ticks every ship stands on its stop and stays");
        if (profile == "d21") check(lost_final[0] + lost_final[1] >= 1, "the run lost at least one snapshot that carried a final state");
    }
}

// A near ship behind d21: a lost snapshot is bridged, so it moves in every step.
JAGE_TEST(smoothing, a_near_ghost_runs_on_across_a_lost_snapshot) {
    std::int64_t now = 0;
    LocalHost host(ship_host(now, "d21"));
    sea_rings(host, now);
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = host.server().server()->spawn(kShip);
    sw.get<scene::Transform>(ship)->position = schema::Vec3{300, 0, 0};
    run(host, now, 1.0);
    std::uint64_t still = 0, steps = 0;
    scene::Transform last{}, d{};
    bool have = false;
    for (std::uint32_t f = 0; f < 1200; ++f) {
        sw.get<scene::Transform>(ship)->position.z += kSpeed / 60;
        move_focus(host, kSpeed / 60);
        if (!frame(host, now) || !drawn(host, ship, d)) continue;
        if (have && f >= 120) {
            ++steps;
            if (d.position.z == last.position.z) ++still;
        }
        last = d;
        have = true;
    }
    const ClientStats& s = host.client(0).client()->stats();
    std::printf("  %llu steps, %llu without movement; %llu steps run on, lost %llu of %llu snapshots\n", static_cast<unsigned long long>(steps), static_cast<unsigned long long>(still),
                static_cast<unsigned long long>(s.extrapolated), static_cast<unsigned long long>(host.link(0)->incoming_stats().lost), static_cast<unsigned long long>(host.link(0)->incoming_stats().sent));
    check(steps > 500 && still == 0, "no step without movement");
    check(s.extrapolated > 0, "the lost snapshots were run across");
}

// A ship placed elsewhere snaps and never runs along the jump: moving and moved 500 m aside, at rest and moved 10 km or 50 m.
JAGE_TEST(smoothing, a_placed_ghost_snaps_and_never_runs_along_the_jump) {
    struct Case {
        const char* name;
        bool moving;
        float jump;
        double bound;
        bool cut;  // the link loses everything once the new state arrived, so the pair across the jump stays the newest
    };
    const Case cases[4] = {{"moving, 500 m aside", true, 500, 15, false},
                           {"after a rest of 200 ticks, 10 km", false, 10000, 15, false},
                           {"after a rest of 200 ticks, 50 m", false, 50, 1.0, false},
                           {"after a rest of 200 ticks, 50 m, nothing after it", false, 50, 1.0, true}};
    for (const Case& c : cases) {
        std::int64_t now = 0;
        LocalHost host(ship_host(now));
        sea_rings(host, now);
        ecs::World& sw = host.server().world();
        const ecs::Entity ship = host.server().server()->spawn(kShip);
        sw.get<scene::Transform>(ship)->position = schema::Vec3{5000, 0, 0};
        const auto frames = [&](std::uint32_t n, bool move) {
            for (std::uint32_t f = 0; f < n; ++f) {
                if (move) {
                    sw.get<scene::Transform>(ship)->position.z += kSpeed / 60;
                    move_focus(host, kSpeed / 60);
                }
                (void)frame(host, now);
            }
        };
        frames(c.moving ? 180 : 60, c.moving);
        if (!c.moving) frames(400, false);
        sw.get<scene::Transform>(ship)->position.x += c.jump;
        const std::uint32_t before = client_view(host, 0, ship).newest_tick.value;
        double worst = 0, short_of = 0, past = 0;
        bool arrived = false;
        for (std::uint32_t f = 0; f < 240; ++f) {
            frames(1, c.moving);
            scene::Transform d{};
            if (!drawn(host, ship, d)) continue;
            const double old_place = std::fabs(static_cast<double>(d.position.x) - 5000), new_place = std::fabs(static_cast<double>(d.position.x) - (5000.0 + static_cast<double>(c.jump)));
            if (!arrived && client_view(host, 0, ship).newest_tick.value != before) {
                arrived = true;
                if (c.cut) cut_link(host);
            }
            if (c.moving) worst = std::max(worst, std::min(old_place, new_place));
            else if (arrived) {
                short_of = std::max(short_of, new_place);
                past = std::max(past, static_cast<double>(d.position.x) - (5000.0 + static_cast<double>(c.jump)));
            } else worst = std::max(worst, old_place);
        }
        std::printf("  %s: off the old or new place at most %.3f m, after the arrival off the new place at most %.3f m, past it %.4f m\n", c.name, worst, short_of, past);
        if (c.moving) check(worst <= c.bound, "a moving ship moved aside is drawn on its old course or at its new place, never between or beyond");
        else {
            check(arrived && worst <= 0.1, "a resting ship stands on its place until its new state arrived");
            check(short_of <= c.bound && past <= 0.001, "then it is drawn at its new place and never past it");
        }
    }
}

// A rest left unconfirmed past the keyframe age (the server's datagrams lost for 75 ticks after the first carrier arrived): the
// second acknowledgement makes its snapshot the baseline, so the ship's next update after the confirmation is no keyframe.
JAGE_TEST(smoothing, a_rest_confirmed_late_leaves_no_keyframe_behind) {
    std::int64_t now = 0;
    LocalHost host(ship_host(now));
    sea_rings(host, now);
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = host.server().server()->spawn(kShip);
    sw.get<scene::Transform>(ship)->position = schema::Vec3{300, 0, 0};
    for (std::uint32_t f = 0; f < 120; ++f) {
        sw.get<scene::Transform>(ship)->position.z += kSpeed / 60;
        (void)frame(host, now);
    }
    const ServerStats& ss = host.server().server()->stats();
    const std::uint32_t before = client_view(host, 0, ship).newest_tick.value;
    bool cut = false;
    for (std::uint32_t f = 0; f < 60 && !cut; ++f) {
        (void)frame(host, now);
        if (client_view(host, 0, ship).newest_tick.value != before) {
            net::SimProfile clean{}, lost{};
            lost.loss = 1;
            (void)host.set_profile(0, clean, lost);
            cut = true;
        }
    }
    const std::uint64_t keyframes_cut = ss.keyframes;
    for (std::uint32_t f = 0; f < 150; ++f) (void)frame(host, now);
    (void)host.set_profile(0, "none");
    for (std::uint32_t f = 0; f < 90; ++f) (void)frame(host, now);
    const std::uint64_t keyframes_rest = ss.keyframes, repeats = ss.rest_repeats;
    for (std::uint32_t f = 0; f < 30; ++f) (void)frame(host, now);
    const bool confirmed = ss.rest_repeats == repeats;
    sw.get<scene::Transform>(ship)->position.z += 1;
    for (std::uint32_t f = 0; f < 10; ++f) (void)frame(host, now);
    std::printf("  keyframes while the rest went unconfirmed %llu; after its confirmation and one move %llu; rest confirmed: %s\n",
                static_cast<unsigned long long>(keyframes_rest - keyframes_cut), static_cast<unsigned long long>(ss.keyframes - keyframes_rest), confirmed ? "yes" : "no");
    check(cut && keyframes_rest > keyframes_cut, "the repeats past the keyframe age went whole");
    check(confirmed, "the second acknowledgement ended the repeats");
    check(ss.keyframes == keyframes_rest, "the update after the confirmation goes against the confirming snapshot, no keyframe");
}

// A ship the server disables and sends no more holds at the disabled state: a pair across the toggle is no pace.
JAGE_TEST(smoothing, a_pair_across_an_enable_toggle_holds) {
    std::int64_t now = 0;
    LocalHost host(ship_host(now));
    sea_rings(host, now);
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = host.server().server()->spawn(kShip);
    sw.get<scene::Transform>(ship)->position = schema::Vec3{5000, 0, 0};
    for (std::uint32_t f = 0; f < 180; ++f) {
        sw.get<scene::Transform>(ship)->position.z += kSpeed / 60;
        move_focus(host, kSpeed / 60);
        (void)frame(host, now);
    }
    const float off_z = sw.get_read<scene::Transform>(ship)->position.z;
    sw.set_enabled(ship, false);
    double worst = 0;
    bool disabled = false, cut = false;
    ClientReplication& client = *host.client(0).client();
    const std::uint32_t before = client_view(host, 0, ship).newest_tick.value;
    for (std::uint32_t f = 0; f < 240; ++f) {
        (void)frame(host, now);
        // the pair across the toggle stays the newest: nothing after the disabled state arrives
        if (!cut && client_view(host, 0, ship).newest_tick.value != before) {
            cut = true;
            cut_link(host);
        }
        const ecs::Entity e = client.ghost_entity(host.server().server()->ghost_info(ship).id);
        if (!host.client(0).world().alive(e) || host.client(0).world().enabled(e)) continue;
        disabled = true;
        scene::Transform d{};
        if (drawn(host, ship, d)) worst = std::max(worst, std::fabs(static_cast<double>(d.position.z - off_z)));
    }
    std::printf("  disabled on the client: %s; off the disabled state at most %.4f m\n", disabled ? "yes" : "no", worst);
    check(disabled && worst <= 0.001, "the disabled ship holds at its disabled state and does not run on");
}
