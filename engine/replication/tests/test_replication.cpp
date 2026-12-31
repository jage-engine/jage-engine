#include <cstdio>
#include <string>

#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/replication/sea.hpp"
#include "jage/test/test.hpp"

using namespace jage::replication;
namespace ecs = jage::ecs;
using jage::test::check;

// The sea's server state after 60 s, pinned on the Mac: every machine must give these bits, as its trigonometry is detmath.
JAGE_TEST(sea, the_server_state_has_the_same_bits_on_every_machine) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 600;
    rules.push_every = 150;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    while (now < 60'000'000'000) host.update(now += 1'000'000'000 / 60);
    std::string bytes;
    for (const ecs::TypeId kind : {ecs::type_id<SeaShip>(), ecs::type_id<SeaNpc>()}) {
        ecs::Query q(host.server().world(), ecs::QueryDesc{{ecs::type_id<jage::scene::Transform>(), kind}, {}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) {
            const auto t = v.get_read<jage::scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i)
                bytes.append(reinterpret_cast<const char*>(&t[i].position), sizeof t[i].position).append(reinterpret_cast<const char*>(&t[i].rotation), sizeof t[i].rotation);
        });
    }
    const std::uint64_t hash = jage::core::fnv1a64(bytes);
    std::printf("  %zu bytes of ship and NPC poses, hash 0x%016llx\n", bytes.size(), static_cast<unsigned long long>(hash));
    check(bytes.size() == 603 * 28, "the ship, the 600 NPCs and the two prefabs on the server");
    check(hash == 0x61b7a059af391b4fULL, "the sea's poses after 60 s are these bits on every machine");
}

// The D21 acceptance scene: a server and two clients behind 100 ms RTT and 2 percent loss. Remote ghosts arrive and interpolate, each
// owned ship is predicted, the server's pushes correct the predictions, and once everything settles every client holds the server's state.
JAGE_TEST(d21, two_clients_hold_the_server_state_and_correct_their_predictions) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 40;
    rules.push_every = 150;
    rules.stop_at = 30 * 20;
    LocalHostOptions o;
    o.clients = 2;
    o.profile = "d21";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    constexpr std::int64_t frame = 1'000'000'000 / 60;
    while (now < 26'000'000'000) {
        now += frame;
        host.update(now);
    }
    for (std::size_t i = 0; i < host.client_count(); ++i) {
        std::string why;
        const bool same = sea_matches(host.server(), host.client(i), why);
        if (!same) std::printf("%s\n", why.c_str());
        check(same, "the client holds the server's replicated state");
        const ClientStats& s = host.client(i).client()->stats();
        std::printf("client %zu: %llu snapshots, %llu stale, %llu corrections, %llu ticks resimulated, rtt %.1f ms, interpolation %.2f ticks, slack %.2f, lead %.2f\n", i,
                    static_cast<unsigned long long>(s.snapshots), static_cast<unsigned long long>(s.stale), static_cast<unsigned long long>(s.corrections),
                    static_cast<unsigned long long>(s.resimulated_ticks), s.rtt_ms, s.interpolation_ticks, s.command_slack, s.lead_ticks);
        check(s.corrections > 0, "the server's pushes correct the prediction");
        check(static_cast<double>(s.corrections) / 20.0 < 1.0, "fewer than one correction per second (D21 section 7)");
        check(s.ghosts == rules.npcs + 2, "every ghost arrived");
    }
    // an owner-only field: the owner holds the server's count of pushes, the other client the default
    ClientReplication& first = *host.client(0).client();
    ecs::Query ships(host.server().world(), ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetGhost>(), ecs::type_id<NetOwner>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    std::uint32_t own = 0, other = 0;
    ships.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const ecs::Entity ce = first.ghost_entity(v.get_read<NetGhost>()[i].id);
            const SeaShip* mine = host.client(0).world().get_read<SeaShip>(ce);
            if (mine == nullptr || v.get_read<SeaShip>()[i].pushes == 0) continue;
            if (v.get_read<NetOwner>()[i].connection == first.connection_id()) own += mine->pushes == v.get_read<SeaShip>()[i].pushes ? 1u : 0u;
            else other += mine->pushes == 0 ? 1u : 0u;
        }
    });
    check(own == 1 && other == 1, "the owner receives its owner-only field, the other client never does");
    const ServerStats& ss = host.server().server()->stats();
    std::printf("server: %llu snapshots, %llu bytes, %llu bodies encoded, %llu shared, %llu inputs applied, %llu missing, %llu late\n",
                static_cast<unsigned long long>(ss.snapshots), static_cast<unsigned long long>(ss.snapshot_bytes), static_cast<unsigned long long>(ss.encoded_bodies),
                static_cast<unsigned long long>(ss.shared_bodies), static_cast<unsigned long long>(ss.inputs_applied), static_cast<unsigned long long>(ss.inputs_missing),
                static_cast<unsigned long long>(ss.inputs_late));
    check(ss.shared_bodies > 0, "connections on one baseline share its body");
}