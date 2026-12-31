#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include "jage/ecs/ecs.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

void run(LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += 1'000'000'000 / 60;
        host.update(now);
    }
}

// Two players on a route of 100 ms there and back that loses 2 % of its packets.
struct TwoShips {
    std::int64_t now = 0;
    LocalHost host;

    static LocalHostOptions options(std::int64_t& now, float interest) {
        LocalHostOptions o;
        o.clients = 2;
        o.server.enter_radius = o.server.leave_radius = interest;
        o.server.auto_in_game = false;  // the sea puts each player in the game once
        o.profile = "d21";
        o.clock = [&now] { return now; };
        o.setup = [](Session& s) {
            SeaRules rules;
            rules.npcs = 4;
            rules.push_every = 0;
            rules.stop_at = 30 * 20;
            install_sea(s, rules);
        };
        return o;
    }
    explicit TwoShips(float interest = -1) : host(options(now, interest)) { run(host, now, 4); }

    ecs::World& server() { return host.server().world(); }
    ecs::World& world(std::size_t i) { return host.client(i).world(); }
    ClientReplication& client(std::size_t i) { return *host.client(i).client(); }
    ecs::Entity ship_of(std::int32_t connection) {
        ecs::Entity e{};
        ecs::Query q(server(), ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetGhost>(), ecs::type_id<NetOwner>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) {
            for (std::uint32_t i = 0; i < v.count; ++i)
                if (v.get_read<NetOwner>()[i].connection == connection) e = v.entities()[i];
        });
        return e;
    }
    void give(ecs::Entity ship, std::size_t to) { server().get<NetOwner>(ship)->connection = client(to).connection_id(); }
    // Whether client i holds the ghost as its own and predicts it, or as another's and neither predicts it nor sends for it.
    bool drives(std::size_t i, std::int32_t ghost, std::int32_t owner, bool own) {
        const ecs::Entity e = client(i).ghost_entity(ghost);
        ecs::World& w = world(i);
        if (!w.alive(e)) return false;
        const NetOwner* o = w.get_read<NetOwner>(e);
        const InputHistory* inputs = client(i).input_history(e, ecs::type_id<SeaHelm>());
        return o != nullptr && o->connection == owner && w.has<NetOwnedLocally>(e) == own && w.has<NetPredicted>(e) == own && w.has<Simulated>(e) == own &&
               (inputs != nullptr && !inputs->empty()) == own;
    }
    int held(std::size_t i) {
        int n = 0;
        ecs::Query mine(world(i), ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        mine.each_chunk([&](ecs::ChunkView& v) { n += static_cast<int>(v.count); });
        return n;
    }
    bool holds_the_living(std::size_t i) {
        int living = 0;
        bool all = true;
        ecs::Query q(server(), ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) {
            living += static_cast<int>(v.count);
            for (const NetGhost& g : v.get_read<NetGhost>()) all = all && world(i).alive(client(i).ghost_entity(g.id));
        });
        return all && held(i) == living;
    }
    // Every client fires once in 37 ticks, so a ship has at most this many shots whoever sails it.
    std::uint32_t most_shots() { return host.server().server()->tick().value / 37 + 1; }
    void settle(const char* what) {
        while (host.server().server()->tick().value < 30 * 20) run(host, now, 0.5);
        run(host, now, 6);
        std::string why;
        for (std::size_t i = 0; i < host.client_count(); ++i) check(sea_matches(host.server(), host.client(i), why), std::string(what) + ": " + why);
    }
};

}  // namespace

// Bug: a client learnt a ghost's owner from its spawn alone. The old owner predicted and commanded a body it had lost, the new one never could.
JAGE_TEST(owner, a_living_body_given_to_another_client_is_predicted_and_driven_by_it_alone) {
    TwoShips t;
    const std::int32_t a = t.client(0).connection_id(), b = t.client(1).connection_id();
    const ecs::Entity ship = t.ship_of(a);
    const std::int32_t ghost = t.server().get_read<NetGhost>(ship)->id;
    check(t.drives(0, ghost, a, true) && t.drives(1, ghost, a, false), "the first client sails its ship, the second sees it");
    const ecs::Entity of_a = t.client(0).ghost_entity(ghost), of_b = t.client(1).ghost_entity(ghost);
    const std::uint64_t despawns = t.client(0).stats().despawns + t.client(1).stats().despawns;

    t.give(ship, 1);
    run(t.host, t.now, 1);
    check(t.drives(0, ghost, b, false), "the first client neither predicts the ship nor sends for it");
    check(t.drives(1, ghost, b, true), "the second predicts it and sends for it");
    check(t.client(0).ghost_entity(ghost) == of_a && t.client(1).ghost_entity(ghost) == of_b && t.client(0).stats().despawns + t.client(1).stats().despawns == despawns,
          "it is the same body on both, without a despawn");
    const std::uint64_t refused = t.host.server().server()->stats().inputs_refused;
    const schema::Vec3 before = t.server().get_read<scene::Transform>(ship)->position;
    run(t.host, t.now, 2);
    const schema::Vec3 after = t.server().get_read<scene::Transform>(ship)->position;
    check(t.server().get_read<SeaHelm>(ship)->throttle > 0 && std::hypot(after.x - before.x, after.z - before.z) > 5, "the second client's helm drives it on the server");
    check(t.host.server().server()->stats().inputs_refused == refused, "no command for it is refused any more");

    t.give(ship, 0);
    run(t.host, t.now, 2);
    check(t.drives(0, ghost, a, true) && t.drives(1, ghost, a, false), "given back, the first client sails it again");
    const std::uint32_t shots = t.server().get_read<SeaShip>(ship)->shots;
    std::printf("  %u shots, at most %u fired\n", shots, t.most_shots());
    check(shots <= t.most_shots(), "no press of an earlier hold fires again");
    // who comes later sees the present owner
    t.give(ship, 1);
    (void)t.host.add_client();
    run(t.host, t.now, 2);
    check(t.drives(2, ghost, b, false) && t.drives(1, ghost, b, true), "a client that joins now sees the second one's ship");
    t.host.remove_client(2);
    (void)t.host.add_client();
    run(t.host, t.now, 2);
    check(t.drives(2, ghost, b, false) && t.drives(1, ghost, b, true), "and so does one that connects again");
    t.settle("at rest every client holds the server's state");
}

// Bug: the way from the predicted to the interpolated pose was stored as a fading offset and dropped before it was drawn, so the body jumped it.
JAGE_TEST(owner, a_body_a_client_gives_up_goes_back_to_its_interpolated_place_without_a_jump) {
    TwoShips t;
    const ecs::Entity ship = t.ship_of(t.client(0).connection_id());
    const std::int32_t ghost = t.server().get_read<NetGhost>(ship)->id;
    const ecs::Entity seen = t.client(0).ghost_entity(ghost);
    const auto drawn = [&] { return t.world(0).get_read<scene::Transform>(seen)->position; };
    const auto apart = [](const schema::Vec3& p, const schema::Vec3& q) { return static_cast<double>(std::hypot(p.x - q.x, p.z - q.z)); };
    double lag = 0;
    const auto longest = [&](int frames) {
        double most = 0;
        for (int f = 0; f < frames; ++f) {
            const schema::Vec3 before = drawn();
            run(t.host, t.now, 1.0 / 60);
            most = std::max(most, apart(before, drawn()));
            scene::Transform simulated;
            if (!t.world(0).has<NetPredicted>(seen) && t.client(0).simulated_pose(seen, simulated)) lag = std::max(lag, apart(drawn(), simulated.position));
        }
        return most;
    };
    const double sailing = longest(60);
    t.give(ship, 1);
    const double after = longest(90);
    std::printf("  a frame's way: %.3f m under sail, %.3f m after the handover, over a lag of %.2f m\n", sailing, after, lag);
    check(!t.world(0).has<NetPredicted>(seen) && lag > 0.5, "the first client gives the ship up and draws it off its interpolated place");
    check(after < sailing * 1.1 + static_cast<double>(ClientConfig{}.correction_speed) / 60 + 0.02, "no frame moves it further than its speed and the fade's");
}

// Bug: the bit of an interpolated body was the spawn's, so a span the old owner had only predicted and then skipped left its copy disabled.
JAGE_TEST(owner, a_body_given_up_while_disabled_is_enabled_again_after_a_long_frame) {
    TwoShips t;
    const ecs::Entity ship = t.ship_of(t.client(0).connection_id());
    const ecs::Entity seen = t.client(0).ghost_entity(t.server().get_read<NetGhost>(ship)->id);
    t.server().set_enabled(ship, false);
    for (int f = 0; f < 30 && t.world(0).enabled(seen); ++f) run(t.host, t.now, 1.0 / 60);
    check(!t.world(0).enabled(seen), "the owner's copy is disabled with the server's");
    t.give(ship, 1);
    t.server().set_enabled(ship, true);
    t.now += 700'000'000;
    t.host.update(t.now);
    run(t.host, t.now, 1.5);
    check(!t.world(0).has<NetPredicted>(seen) && t.world(0).enabled(seen), "the first client holds it enabled, as the server does");
}

// The body changes hands twice inside one round trip: its owner hears of it once and starts its input from nothing, as the server does.
JAGE_TEST(owner, a_body_given_away_and_back_within_a_round_trip_fires_no_press_twice) {
    TwoShips t;
    const std::int32_t a = t.client(0).connection_id();
    const ecs::Entity ship = t.ship_of(a);
    const std::int32_t ghost = t.server().get_read<NetGhost>(ship)->id;
    run(t.host, t.now, 4);
    for (int i = 0; i < 3; ++i) {
        t.give(ship, 1);
        run(t.host, t.now, 0.04);
        t.give(ship, 0);
        run(t.host, t.now, 1.5);
        check(t.drives(0, ghost, a, true) && t.drives(1, ghost, a, false), "its owner sails on");
        check(t.server().get_read<SeaHelm>(ship)->throttle > 0, "and its helm reaches the server");
    }
    const std::uint32_t shots = t.server().get_read<SeaShip>(ship)->shots;
    std::printf("  %u shots, at most %u fired\n", shots, t.most_shots());
    check(shots <= t.most_shots(), "no press fires twice");
    t.settle("at rest both clients hold the server's state");
}

// A client whose interest leaves the body out gets it as its own with the spawn, and hears of the loss while it still holds it.
JAGE_TEST(owner, a_body_out_of_a_clients_interest_arrives_as_its_own) {
    TwoShips t(2000);
    const std::int32_t a = t.client(0).connection_id(), b = t.client(1).connection_id();
    const ecs::Entity ship = t.ship_of(a);
    const std::int32_t ghost = t.server().get_read<NetGhost>(ship)->id;
    const ecs::Entity first = t.host.server().server()->connection(a), second = t.host.server().server()->connection(b);
    schema::Vec3d stands{};
    check(scene::place_of(t.server(), ship, stands), "the ship has a place");
    // the first one looks on from where the ship was, as it owns nothing else to look from
    for (const ecs::Entity e : {first, second}) t.server().add(e, ecs::type_id<NetFocus>());
    t.server().get<NetFocus>(first)->position = stands;
    t.server().get<NetFocus>(second)->position = {1e6, 0, 1e6};
    run(t.host, t.now, 1);
    check(!t.world(1).alive(t.client(1).ghost_entity(ghost)), "the second client does not hold the ship");
    t.give(ship, 1);
    run(t.host, t.now, 1);
    check(t.drives(1, ghost, b, true) && t.drives(0, ghost, b, false), "it spawns there as its own, and the first client gives it up");
    t.give(ship, 0);
    run(t.host, t.now, 1);
    check(t.drives(0, ghost, a, true), "given back, the first client sails it");
    check(!t.world(1).alive(t.client(1).ghost_entity(ghost)), "and it leaves the second one's interest again");
}

// Bug: a client the server took out of the game was told nothing: a body that died meanwhile stood in its world for good.
JAGE_TEST(interest, a_client_out_of_the_game_holds_no_ghost_and_comes_back_to_the_living_ones) {
    for (const double away : {2.0, 0.05}) {  // longer and shorter than a round trip
        TwoShips t;
        const std::int32_t a = t.client(0).connection_id(), b = t.client(1).connection_id();
        const ecs::Entity player = t.host.server().server()->connection(b), ship = t.ship_of(b);
        const std::int32_t ghost = t.server().get_read<NetGhost>(ship)->id;
        run(t.host, t.now, 2);
        check(t.holds_the_living(1) && t.held(1) == 6, "in the game it holds both ships and the four others");
        const auto newest = [&] {
            const InputHistory* h = t.host.server().server()->input_history(ship, ecs::type_id<SeaHelm>());
            return h != nullptr && h->newest().valid() ? h->newest().value : 0u;
        };
        const std::uint32_t last = newest();
        t.server().remove(player, ecs::type_id<NetInGame>());
        t.server().destroy(t.ship_of(a));
        run(t.host, t.now, away);
        check(last != 0 && newest() <= last, "what it sends for its ship before it hears of that is not taken");
        if (away > 1) check(t.held(1) == 0, "out of the game it holds none");
        const std::uint64_t snapshots = t.client(1).stats().snapshots;
        if (away > 1) {
            run(t.host, t.now, 1);
            check(t.client(1).stats().snapshots == snapshots, "and is sent none once it said so");
        }
        t.server().add(player, ecs::type_id<NetInGame>());
        run(t.host, t.now, 2);
        check(t.holds_the_living(1) && t.held(1) == 5, "back in the game it holds exactly the living");
        check(t.drives(1, ghost, b, true) && t.server().get_read<SeaHelm>(ship)->throttle > 0, "and sails its own ship");
        const std::uint32_t shots = t.server().get_read<SeaShip>(ship)->shots;
        std::printf("  %.2f s away: %u shots, at most %u fired\n", away, shots, t.most_shots());
        check(shots <= t.most_shots(), "no press from before fires again");
    }
}
