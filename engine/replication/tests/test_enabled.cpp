#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/net/token.hpp"
#include "jage/replication/character.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"

#include "../src/internal.hpp"
#include "jage/ecs/relayout.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

struct ReplLink {
    schema::EntityRef target{};
};
JAGE_SCHEMA_TRAITS(ReplLink);
JAGE_COMPONENT_IMPL(ReplLink, 1) {
    b.internal();
    JAGE_FIELD(target).replicated();
}

struct ReplNames {
    schema::StringId first{}, second{}, third{};
};
JAGE_SCHEMA_TRAITS(ReplNames);
JAGE_COMPONENT_IMPL(ReplNames, 1) {
    b.internal();
    JAGE_FIELD(first).replicated();
    JAGE_FIELD(second).replicated();
    JAGE_FIELD(third).replicated();
}

struct ReplGate {
    std::int32_t mode = 0;
};
JAGE_SCHEMA_TRAITS(ReplGate);
JAGE_COMPONENT_IMPL(ReplGate, 1) {
    b.internal();
    b.enableable();
    JAGE_FIELD(mode).replicated();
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

const NetTime* net_time(ecs::World& w) {
    const NetTime* t = nullptr;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = &v.get_read<NetTime>()[0]; });
    return t;
}

template <typename T> ecs::Entity first_ghost(ecs::World& w) {
    ecs::Entity e{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<T>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && !e.valid()) e = v.entities()[0]; });
    return e;
}

// A predicted ghost's simulated position: a fading correction is drawn over it until the next step.
schema::Vec3 simulated_position(ClientReplication& c, ecs::World& w, ecs::Entity e) {
    scene::Transform t = *w.get_read<scene::Transform>(e);
    (void)c.simulated_pose(e, t);
    return t.position;
}

bool same_place(const schema::Vec3& a, const schema::Vec3& b) { return std::fabs(a.x - b.x) <= 0.001f && std::fabs(a.y - b.y) <= 0.001f && std::fabs(a.z - b.z) <= 0.001f; }

LocalHostOptions sea_host(std::int64_t& now, const SeaRules& rules, const char* profile) {
    LocalHostOptions o;
    o.clients = 1;
    o.profile = profile;
    o.clock = [&now] { return now; };
    o.setup = [rules](Session& s) { install_sea(s, rules); };
    return o;
}

}  // namespace

JAGE_TEST(enabled, a_peer_refresh_keeps_the_same_unowned_mirror_of_a_player) {
    SessionOptions options;
    options.role = NetRole::Server;
    Session session(options);
    auto& w = session.world();
    auto& server = *session.server();
    GhostConfig config;
    config.name = "jage.peer.player";
    const auto prefab = w.create<scene::Transform, NetOwner>();
    check(server.register_prefab(prefab, config), "the player prefab registers");
    const auto player = server.spawn(w.get_read<NetGhost>(prefab)->type, 47);
    const auto mirror = server.peer_mirror({}, server.peer_snapshot(player));
    check(w.alive(mirror) && !w.enabled(mirror) && !w.has<NetOwner>(mirror), "a remote connection id never becomes a local owner");
    w.get<scene::Transform>(player)->position.x = 165;
    const auto updated = server.peer_mirror(mirror, server.peer_snapshot(player));
    check(updated == mirror && w.alive(updated) && !w.has<NetOwner>(updated) && w.get_read<scene::Transform>(updated)->position.x == 165,
          "the next snapshot updates the existing mirror in place");
}

// The server moves an interpolated NPC by 5 m and disables it in one call: the client holds the pose before it until its timeline reaches
// the toggle's tick, then disables the ghost there, never between the two poses, and enables it again under the same id.
JAGE_TEST(enabled, an_interpolated_ghost_toggles_at_its_tick_and_keeps_id_and_pose) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 3);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity npc = first_ghost<SeaNpc>(sw);
    const std::int32_t id = sw.get_read<NetGhost>(npc)->id;
    const ecs::Entity ce = client.ghost_entity(id);
    check(cw.alive(ce) && cw.enabled(ce), "the NPC is an enabled ghost on the client");
    const NetTick last{host.server().server()->tick().value};
    const schema::Vec3 old = sw.get_read<scene::Transform>(npc)->position;
    sw.get<scene::Transform>(npc)->position.x += 5;
    sw.set_enabled(npc, false);
    const NetTick toggled{last.value + 1};
    const schema::Vec3 stood = sw.get_read<scene::Transform>(npc)->position;
    // the time a frame shows: NetTime's partial tick, the tick moved towards less one plus the fraction
    const auto view = [&] { const NetTime* t = net_time(cw); return static_cast<double>(t->interpolation_tick.value) - 1 + static_cast<double>(t->interpolation_fraction); };
    double before = 0, at = 0;
    std::uint32_t held = 0;
    bool flipped = false, between = false;
    for (int f = 0; f < 60 && !flipped; ++f) {
        before = view();
        now += kFrame;
        host.update(now);
        flipped = !cw.enabled(ce);
        at = view();
        const schema::Vec3 shown = cw.get_read<scene::Transform>(ce)->position;
        if (at >= last.value && at < toggled.value && !flipped) {
            ++held;
            between = between || !same_place(shown, old);
        }
    }
    std::printf("  toggled at server tick %u: the client disabled it at interpolation time %.3f, the frame before stood at %.3f\n", toggled.value, at, before);
    check(flipped, "the client disables the ghost");
    check(before < toggled.value + 0.51 && at >= toggled.value && at <= toggled.value + 1.0, "in the first step after its interpolation timeline reaches the toggle's tick");
    check(held > 0 && !between, "across the toggle's span it holds the pose before it, no blend towards the disabled one");
    check(same_place(cw.get_read<scene::Transform>(ce)->position, stood), "where the server's NPC stood when it was disabled");
    run(host, now, 1);
    check(!cw.enabled(ce) && client.ghost_entity(id) == ce, "it stays disabled, the same entity under the same ghost id");
    check(same_place(cw.get_read<scene::Transform>(ce)->position, stood), "a disabled ghost keeps its pose");
    sw.set_enabled(npc, true);
    run(host, now, 1);
    check(cw.enabled(ce) && client.ghost_entity(id) == ce && cw.get_read<NetGhost>(ce)->id == id, "enabled again: the same entity, the same ghost id");
    check(!same_place(cw.get_read<scene::Transform>(ce)->position, stood), "and it drifts on");
    check(client.stats().spawns == 2 && client.stats().despawns == 0, "no respawn: the ship and the NPC spawned once");
}

// The server disables the client's own predicted ship: a correction the owner replays, the ship stops, owner, marks and input history
// stay; enabled again it sails, and once the sea settles the client holds the server's state with the bit.
JAGE_TEST(enabled, a_predicted_owned_ghost_toggle_is_a_correction_and_keeps_its_owner_state) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    rules.stop_at = 30 * 8;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 3);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity ship = first_ghost<SeaShip>(sw);
    const std::int32_t id = sw.get_read<NetGhost>(ship)->id;
    const ecs::Entity ce = client.ghost_entity(id);
    check(cw.alive(ce) && cw.has<NetPredicted>(ce) && cw.has<NetOwnedLocally>(ce), "the client predicts its own ship");
    const InputHistory* inputs = client.input_history(ce, ecs::type_id<SeaHelm>());
    check(inputs != nullptr && !inputs->empty(), "the owner samples its helm");
    const std::uint64_t corrections = client.stats().corrections;
    sw.set_enabled(ship, false);
    run(host, now, 1);
    const std::uint64_t on_disable = client.stats().corrections;
    check(!cw.enabled(ce), "the owner's ship is disabled");
    check(on_disable > corrections, "the mispredicted toggle is a correction");
    const schema::Vec3 moored = simulated_position(client, cw, ce);
    check(same_place(moored, sw.get_read<scene::Transform>(ship)->position), "the replay left it where the server holds it");
    const NetTick last_input = inputs != nullptr ? inputs->newest() : NetTick{};
    run(host, now, 0.5);
    check(same_place(simulated_position(client, cw, ce), moored), "a disabled ship does not sail on its owner's client");
    check(client.ghost_entity(id) == ce && cw.has<NetPredicted>(ce) && cw.has<NetOwnedLocally>(ce) && cw.get_read<NetOwner>(ce)->connection == client.connection_id(),
          "the same ghost, still predicted, owned and owned locally");
    inputs = client.input_history(ce, ecs::type_id<SeaHelm>());
    check(inputs != nullptr && inputs->at(last_input) != nullptr && inputs->at(last_input)->tick == last_input, "the owner keeps its input history");
    SeaHelm neutral{1, 1, {}};
    if (inputs != nullptr && !inputs->empty()) client.input_value(ecs::type_id<SeaHelm>(), (*inputs)[inputs->size() - 1].value, &neutral);
    check(inputs != nullptr && inputs->newest().newer_than(last_input) && neutral.turn == 0 && neutral.throttle == 0,
          "and samples the neutral input for a disabled target");
    sw.set_enabled(ship, true);
    run(host, now, 1);
    check(cw.enabled(ce) && client.stats().corrections > on_disable, "enabled again, through a correction");
    inputs = client.input_history(ce, ecs::type_id<SeaHelm>());
    check(inputs != nullptr && inputs->newest().newer_than(last_input), "its inputs flow again");
    check(!same_place(simulated_position(client, cw, ce), moored), "and it sails");
    run(host, now, 6);
    std::string why;
    const bool same = sea_matches(host.server(), host.client(0), why);
    if (!same) std::printf("  %s\n", why.c_str());
    check(same, "settled, the client holds the server's state");
    const std::uint64_t settled = client.stats().corrections;
    sw.set_enabled(ship, false);
    run(host, now, 1);
    check(!cw.enabled(ce) && sea_matches(host.server(), host.client(0), why), "a toggle of a ship at rest reaches it as well");
    check(client.stats().corrections == settled + 1, "as one correction, though the state is the same but for the bit");
    check(client.stats().spawns == 1 && client.stats().despawns == 0, "no respawn");
}

// A ghost that holds an EntityRef to another: the reference names the same client entity through a disable and an enable of its target.
// The link itself is disabled in the tick it is made, so the client holds it disabled from its first frame.
JAGE_TEST(enabled, an_entity_ref_to_a_toggled_ghost_survives) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 1);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity npc = first_ghost<SeaNpc>(sw);
    const ecs::Entity link = sw.create<scene::Transform, ReplLink, NetGhost>();
    sw.get<ReplLink>(link)->target.id = npc.id();
    sw.set_enabled(link, false);
    ecs::Entity cl{};
    bool hidden = true;
    for (int f = 0; f < 60; ++f) {
        now += kFrame;
        host.update(now);
        if (!cl.valid() && sw.get_read<NetGhost>(link)->id != 0) cl = client.ghost_entity(sw.get_read<NetGhost>(link)->id);
        if (cl.valid()) hidden = hidden && cw.alive(cl) && !cw.enabled(cl);
    }
    check(cl.valid() && hidden, "a ghost disabled before its first snapshot is disabled on the client from its first frame");
    const ecs::Entity cn = client.ghost_entity(sw.get_read<NetGhost>(npc)->id);
    check(cw.alive(cn) && cw.alive(cl) && cw.get_read<ReplLink>(cl)->target.id == cn.id(), "the link names the client's NPC");
    sw.set_enabled(npc, false);
    run(host, now, 1);
    check(!cw.enabled(cn), "the NPC is disabled on the client");
    check(cw.alive(cn) && cw.get_read<ReplLink>(cl)->target.id == cn.id(), "the link still names it");
    sw.set_enabled(npc, true);
    run(host, now, 1);
    check(cw.enabled(cn) && cw.get_read<ReplLink>(cl)->target.id == cn.id(), "and names it enabled again");
    sw.set_enabled(link, true);
    run(host, now, 1);
    check(cw.enabled(cl), "the link is enabled when the server enables it");
}

// Every snapshot that carries the toggle is lost: the unacknowledged version goes again in a later one.
JAGE_TEST(enabled, a_toggle_lost_on_the_wire_is_sent_again) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 3);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity npc = first_ghost<SeaNpc>(sw);
    const ecs::Entity ce = client.ghost_entity(sw.get_read<NetGhost>(npc)->id);
    net::SimProfile lan, lost;
    (void)net::sim_profile("lan", lan);
    lost = lan;
    lost.loss = 1;
    (void)host.set_profile(0, lan, lost);
    sw.set_enabled(npc, false);
    const NetTick toggled{host.server().server()->tick().value + 1};
    run(host, now, 0.3);
    check(cw.enabled(ce), "nothing arrives while the link drops every snapshot");
    (void)host.set_profile(0, lan, lan);
    run(host, now, 1);
    check(!cw.enabled(ce), "the toggle arrives once the link recovers");
    check(client.ghost_info(ce).newest_tick.newer_than(toggled), "in a snapshot later than the one that first carried it");
}

// The cost of a toggle on the wire: 64 NPCs of a settled sea toggled at once, each snapshot that carries the toggle against an empty one,
// on a link without delay and on d21 without its loss, where every snapshot until the acknowledgement carries it.
JAGE_TEST(enabled, a_toggle_costs_one_update_record) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 64;
    rules.stop_at = 30 * 2;
    LocalHost host(sea_host(now, rules, "none"));
    run(host, now, 5);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    const ServerStats& stats = host.server().server()->stats();
    std::vector<ecs::Entity> npcs;
    ecs::Query q(sw, ecs::QueryDesc{{ecs::type_id<SeaNpc>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { for (const ecs::Entity e : v.entities()) npcs.push_back(e); });
    check(npcs.size() == 64, "64 NPCs");
    // the bytes of the next snapshot the server sends
    auto next_snapshot = [&] {
        const std::uint64_t n = stats.snapshots, bytes = stats.snapshot_bytes;
        while (stats.snapshots == n) {
            now += kFrame;
            host.update(now);
        }
        return stats.snapshot_bytes - bytes;
    };
    auto toggle = [&](bool on) {
        for (const ecs::Entity e : npcs) sw.set_enabled(e, on);
        return next_snapshot();
    };
    auto disabled_on_client = [&] {
        std::uint32_t n = 0;
        for (const ecs::Entity e : npcs) n += cw.enabled(host.client(0).client()->ghost_entity(sw.get_read<NetGhost>(e)->id)) ? 0u : 1u;
        return n;
    };
    const std::uint64_t idle = next_snapshot();
    check(next_snapshot() == idle, "a settled sea sends empty snapshots of one size");
    const std::uint64_t first = toggle(false);
    run(host, now, 1);
    check(disabled_on_client() == 64, "every NPC is disabled on the client");
    const std::uint64_t idle_after = next_snapshot();
    const std::uint64_t on = toggle(true);
    run(host, now, 1);
    check(disabled_on_client() == 0, "and enabled again");
    const std::uint64_t off = toggle(false);
    run(host, now, 1);
    check(disabled_on_client() == 64, "and disabled again");
    auto bits = [&](std::uint64_t bytes) { return static_cast<double>(bytes - idle) * 8 / 64; };
    std::printf("  empty snapshot %llu bytes; per toggle: %.2f bits after a quiet of 3 s (a keyframe), then %.2f bits to enable and %.2f to disable\n",
                static_cast<unsigned long long>(idle), bits(first), bits(on), bits(off));
    check(idle_after == idle, "acknowledged, a toggle is sent no more");
    check(bits(first) > bits(on), "after the keyframe age the first toggle goes whole, like any change");
    check(bits(on) > 0 && bits(on) <= 40 && bits(off) > 0 && bits(off) <= 40, "a toggle against a young baseline is one update record without a changed component");
    // d21 without its loss: the record goes in every snapshot until the one that carried it is acknowledged
    net::SimProfile d21;
    (void)net::sim_profile("d21", d21);
    d21.loss = 0;
    (void)host.set_profile(0, d21, d21);
    run(host, now, 2);
    const std::uint64_t idle21 = next_snapshot();
    check(next_snapshot() == idle21, "on d21 the settled sea sends empty snapshots of one size");
    auto carried = [&](bool on, std::uint32_t& snapshots) {
        for (const ecs::Entity e : npcs) sw.set_enabled(e, on);
        std::uint64_t extra = 0;
        snapshots = 0;
        for (std::uint64_t b = next_snapshot(); b != idle21 && snapshots < 60; b = next_snapshot()) {
            extra += b - idle21;
            ++snapshots;
        }
        return static_cast<double>(extra) * 8 / 64;
    };
    std::uint32_t n_on = 0, n_off = 0;
    const double whole = carried(true, n_on);
    run(host, now, 1);
    const double young = carried(false, n_off);
    run(host, now, 1);
    std::printf("  d21 without loss: %.2f bits per toggle over %u snapshots after a quiet (keyframes), %.2f over %u against a young baseline\n", whole, n_on, young, n_off);
    check(disabled_on_client() == 64, "on d21 every NPC is disabled on the client");
    check(n_off >= 2 && n_off <= 8, "the record goes until the round trip acknowledges it");
}

// The server writes no input into a disabled target and spends the presses of its disabled ticks: none fires once it is enabled again.
JAGE_TEST(enabled, a_disabled_target_takes_no_input_and_a_press_made_meanwhile_never_fires) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 1);
    ServerReplication& server = *host.server().server();
    ecs::World& sw = host.server().world();
    const ecs::Entity boat = sw.create<scene::Transform, SeaShip, SeaHelm, NetGhost>();
    InputHistory* history = server.input_history(boat, ecs::type_id<SeaHelm>(), true);
    check(history != nullptr, "an input stream the test writes");
    SeaHelm helm{};
    std::vector<std::uint8_t> image;
    auto feed = [&](double seconds) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) {
            helm.turn += 0.01f;
            server.input_image(ecs::type_id<SeaHelm>(), &helm, image);
            for (std::uint32_t k = 1; k <= 3; ++k) history->add(NetTick{server.tick().value + k}, image);
            now += kFrame;
            host.update(now);
        }
    };
    auto shots = [&] { return sw.get_read<SeaShip>(boat)->shots; };
    feed(0.5);
    helm.fire.count = 1;
    feed(0.5);
    check(shots() == 1, "a press fires once");
    sw.set_enabled(boat, false);
    const float held = sw.get_read<SeaHelm>(boat)->turn;
    helm.fire.count = 6;
    feed(0.5);
    check(sw.get_read<SeaHelm>(boat)->turn == held, "a disabled target's input component is not written");
    sw.set_enabled(boat, true);
    feed(0.5);
    check(sw.get_read<SeaHelm>(boat)->turn != held, "enabled, it takes input again");
    check(shots() == 1, "the five presses made while it was disabled never fire");
    helm.fire.count = 7;
    feed(0.5);
    check(shots() == 2, "a press made once it is enabled fires");
}

// Bug: a client's history counted its presses from zero again after a clear, so a press in the next tick stood below what the server had counted.
JAGE_TEST(enabled, a_press_in_the_tick_after_a_cleared_history_fires_once) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 4);
    ServerReplication& server = *host.server().server();
    ClientReplication& client = *host.client(0).client();
    const std::uint64_t type = ecs::type_id<SeaHelm>();
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = first_ghost<SeaShip>(sw);
    const ecs::Entity mine = client.ghost_entity(sw.get_read<NetGhost>(ship)->id);
    auto shots = [&] { return sw.get_read<SeaShip>(ship)->shots; };
    const std::uint32_t shots0 = shots(), tick0 = server.tick().value;
    check(shots0 >= 2, "the ship fired before");
    // the client's pattern presses in every tick 37 divides
    for (int i = 0; i < 3; ++i) {
        for (int f = 0; f < 200 && client.predicted_tick().value % 37 != 36; ++f) run(host, now, 1.0 / 60);
        InputHistory* history = client.input_history(mine, type);
        check(client.predicted_tick().value % 37 == 36 && history != nullptr && !history->empty(), "the next tick presses");
        if (history != nullptr) history->clear();
        run(host, now, 0.5);
    }
    run(host, now, 1);
    const std::uint32_t due = server.tick().value / 37 - tick0 / 37;
    std::printf("  %u presses in %u ticks, %u shots\n", due, server.tick().value - tick0, shots() - shots0);
    check(shots() - shots0 == due, "every press fires once on the server");
}

// Bug: after a clear of a stream the game writes on the server, the first presses stood below the count of the old stream.
JAGE_TEST(enabled, a_cleared_stream_of_the_server_counts_from_nothing) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 1);
    ServerReplication& server = *host.server().server();
    ecs::World& sw = host.server().world();
    const ecs::Entity boat = sw.create<scene::Transform, SeaShip, SeaHelm, NetGhost>();
    // the first send makes it a simulated ghost, which the ship's own step asks for
    run(host, now, 0.2);
    check(sw.has<Simulated>(boat), "the boat is simulated");
    InputHistory* history = server.input_history(boat, ecs::type_id<SeaHelm>(), true);
    check(history != nullptr, "an input stream the test writes");
    SeaHelm helm{};
    std::vector<std::uint8_t> image;
    auto feed = [&](std::uint32_t presses) {
        helm.fire.count = presses;
        server.input_image(ecs::type_id<SeaHelm>(), &helm, image);
        for (int f = 0; f < 30; ++f) {
            for (std::uint32_t k = 1; k <= 3; ++k) history->add(NetTick{server.tick().value + k}, image);
            now += kFrame;
            host.update(now);
        }
    };
    auto shots = [&] { return sw.get_read<SeaShip>(boat)->shots; };
    feed(5);
    check(shots() == 5, "five presses fire");
    history->clear();
    feed(1);
    check(shots() == 6, "the first press of the new stream fires");
}

// An interpolated ghost the client toggles itself keeps the client's bit until the server toggles it; a predicted ghost keeps the server's.
JAGE_TEST(enabled, a_clients_own_toggle_of_an_interpolated_ghost_stands_until_the_servers_next) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 3);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity npc = first_ghost<SeaNpc>(sw);
    const ecs::Entity ce = client.ghost_entity(sw.get_read<NetGhost>(npc)->id);
    cw.set_enabled(ce, false);
    run(host, now, 1);
    check(!cw.enabled(ce), "the client's own toggle of an interpolated ghost stands");
    sw.set_enabled(npc, false);
    run(host, now, 1);
    sw.set_enabled(npc, true);
    run(host, now, 1);
    check(cw.enabled(ce), "until the server's next toggle of it");
    cw.set_enabled(ce, false);
    run(host, now, 1);
    check(!cw.enabled(ce), "and stands again after that");
    const ecs::Entity ship = client.ghost_entity(sw.get_read<NetGhost>(first_ghost<SeaShip>(sw))->id);
    check(cw.has<NetPredicted>(ship), "the client predicts its ship");
    cw.set_enabled(ship, false);
    run(host, now, 1);
    check(cw.enabled(ship), "a predicted ghost keeps the server's bit: the client's toggle is a misprediction the next state corrects");
}

// The owner's ship enabled again after more than neutral_after ticks disabled, its helm held: the client sampled the neutral input meanwhile,
// so the lead holds, the server and the replay apply the same input and the enable is one correction, not one per server state.
JAGE_TEST(enabled, an_owner_enabled_after_a_long_disable_corrects_once) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules, "lan"));
    net::SimProfile d21;
    (void)net::sim_profile("d21", d21);
    d21.loss = 0;
    (void)host.set_profile(0, d21, d21);
    run(host, now, 4);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity ship = first_ghost<SeaShip>(sw);
    const ecs::Entity ce = client.ghost_entity(sw.get_read<NetGhost>(ship)->id);
    const double lead = client.stats().lead_ticks;
    sw.set_enabled(ship, false);
    run(host, now, 5);
    const double lead_disabled = client.stats().lead_ticks;
    check(!cw.enabled(ce) && std::fabs(lead_disabled - lead) < 0.5, "the lead holds while the owner's ship is disabled");
    const std::uint64_t corrections = client.stats().corrections;
    sw.set_enabled(ship, true);
    run(host, now, 2);
    const std::uint64_t after = client.stats().corrections - corrections;
    std::printf("  lead %.2f before, %.2f after 5 s disabled; %llu corrections in the 2 s after the enable\n", lead, lead_disabled, static_cast<unsigned long long>(after));
    check(cw.enabled(ce) && after >= 1 && after <= 2, "the enable is a correction, not a burst of them");
    check(cw.get_read<SeaHelm>(ce)->throttle > 0, "the helm is held again");
}

// The word-wise append writes what one bit at a time writes, at every start offset in a word and across word ends.
JAGE_TEST(wire_format, an_append_matches_bit_wise_writes_at_every_offset) {
    std::uint64_t state = 0x9e3779b97f4a7c15ull;
    const auto next_bit = [&state] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return (state & 1u) != 0;
    };
    std::size_t mismatches = 0;
    for (std::uint32_t offset = 0; offset < 64; ++offset) {
        for (const std::uint32_t length : {1u, 63u, 64u, 65u, 128u, 130u}) {
            std::vector<bool> head(offset), tail(length);
            for (std::uint32_t i = 0; i < offset; ++i) head[i] = next_bit();
            for (std::uint32_t i = 0; i < length; ++i) tail[i] = next_bit();
            BitWriter source, appended, bitwise;
            for (const bool b : tail) source.bit(b);
            for (const bool b : head) {
                appended.bit(b);
                bitwise.bit(b);
            }
            appended.append(source);
            for (const bool b : tail) bitwise.bit(b);
            appended.write(0x5a, 7);
            bitwise.write(0x5a, 7);
            std::vector<std::uint8_t> x, y;
            appended.copy_to(x);
            bitwise.copy_to(y);
            if (appended.bits() != bitwise.bits() || x != y) ++mismatches;
        }
    }
    check(mismatches == 0, "every offset and length writes the bit-wise bytes, " + std::to_string(mismatches) + " differ");
    BitWriter twice, self;
    for (std::uint32_t i = 0; i < 70; ++i) {
        const bool b = next_bit();
        twice.bit(b);
        self.bit(b);
    }
    twice.append(BitWriter(twice));
    self.append(self);
    std::vector<std::uint8_t> x, y;
    twice.copy_to(x);
    self.copy_to(y);
    check(self.bits() == 140 && x == y, "a writer appended to itself doubles its bits");
}

// Bug: a stepped lane's grid integers were subtracted and added in int64, a signed overflow from -8.5e18 to 8.5e18 and on any
// delta a peer sends; a delta leaving a bounded lane's integers is refused.
JAGE_TEST(wire_format, a_stepped_lane_crosses_the_whole_int64_grid) {
    schema::Type t;
    t.size = 8;
    Program p;
    p.type = &t;
    FieldOp op;
    op.code = FieldCode::Stepped;
    op.f64 = true;
    op.stride = 8;
    op.step = 1;
    op.scale = 1;
    p.ops.push_back(op);
    p.defaults.assign(8, 0);
    const double from = -8.5e18, to = 8.5e18;
    std::uint8_t a[8], b[8];
    std::memcpy(a, &from, 8);
    std::memcpy(b, &to, 8);
    BitWriter w;
    encode(p, a, b, w);
    std::vector<std::uint8_t> bytes;
    w.copy_to(bytes);
    BitReader r(bytes);
    std::vector<std::uint8_t> out;
    const bool ok = decode(p, a, r, out) && out.size() >= 8;
    double got = 0;
    if (ok) std::memcpy(&got, out.data(), 8);
    check(ok && got == to, "a lane from -8.5e18 to 8.5e18 arrives whole");
    // a peer's delta of 1000 steps on an 8-bit lane over [0, 255] is refused
    Program q;
    q.type = &t;
    FieldOp bounded = op;
    bounded.code = FieldCode::Quantized;
    bounded.bits = 8;
    q.ops.push_back(bounded);
    q.defaults.assign(8, 0);
    BitWriter hostile;
    hostile.bit(true);
    hostile.bit(true);
    hostile.bit(true);
    hostile.packed(zigzag(1000), 64);
    std::vector<std::uint8_t> wire;
    hostile.copy_to(wire);
    BitReader hr(wire);
    check(!decode(q, nullptr, hr, out), "a hostile delta outside a bounded lane's range is refused");
}

namespace {
// One lane of one op from a zero base, written as a peer would: grid or bits, and the delta.
bool lane_arrives(const Program& p, bool grid, std::int64_t delta, double& got) {
    const FieldOp& op = p.ops[0];
    BitWriter w;
    w.bit(true);
    w.bit(true);
    if (op.code == FieldCode::Quantized || op.code == FieldCode::Stepped) w.bit(grid);
    if (grid && op.code == FieldCode::Stepped && op.f64) w.packed_varint(zigzag(delta));
    else w.packed(zigzag(delta), grid || op.f64 ? 64u : 32u);
    std::vector<std::uint8_t> bytes;
    w.copy_to(bytes);
    BitReader r(bytes);
    std::vector<std::uint8_t> out;
    if (!decode(p, nullptr, r, out) || out.size() < (op.f64 ? 8u : 4u)) return false;
    if (op.f64) {
        std::memcpy(&got, out.data(), 8);
    } else {
        float f = 0;
        std::memcpy(&f, out.data(), 4);
        got = static_cast<double>(f);
    }
    return true;
}
std::int64_t bits_of(float v) {
    std::uint32_t b = 0;
    std::memcpy(&b, &v, 4);
    return static_cast<std::int32_t>(b);
}
}  // namespace

// Bug: a bounded lane's bits (the wire's grid bit 0) reached the field unchecked, NaN, infinity and 3.4e38 on a field over [0, 1];
// a stepped lane took any int64 sum; at 54 bits and more `quantize` gave 2^bits for the range's top, one past its integers.
JAGE_TEST(wire_format, a_bounded_lane_takes_no_value_outside_its_range_in_either_wire_form) {
    schema::Type t4;
    t4.size = 4;
    Program unit;
    unit.type = &t4;
    FieldOp op;
    op.code = FieldCode::Quantized;
    op.stride = 4;
    op.bits = 8;
    op.min = 0;
    op.step = 1.0 / 255.0;
    op.scale = 255.0;
    unit.ops.push_back(op);
    unit.defaults.assign(4, 0);
    double got = 0;
    int refused = 0;
    for (const float hostile : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
                                std::numeric_limits<float>::max(), std::nextafter(1.0f, 2.0f), -0.5f})
        if (!lane_arrives(unit, false, bits_of(hostile), got)) ++refused;
    std::printf("bounded float lane: %d of 6 hostile bit patterns refused\n", refused);
    check(refused == 6, "NaN, both infinities, 3.4e38, the float above 1 and -0.5 are refused as bits");
    check(lane_arrives(unit, false, bits_of(0.5f), got) && got == 0.5, "a value inside the range arrives as bits");
    check(lane_arrives(unit, false, bits_of(1.0f), got) && got == 1.0, "and the range's top");
    check(!lane_arrives(unit, true, 256, got) && !lane_arrives(unit, true, -1, got), "grid integers 256 and -1 are refused");
    check(lane_arrives(unit, true, 255, got) && got == 1.0, "grid integer 255 is the top");
    schema::Type t8;
    t8.size = 8;
    Program stepped;
    stepped.type = &t8;
    FieldOp s = op;
    s.code = FieldCode::Stepped;
    s.f64 = true;
    s.stride = 8;
    s.bits = 64;
    s.step = 0.001;
    s.scale = 1000.0;
    stepped.ops.push_back(s);
    stepped.defaults.assign(8, 0);
    check(!lane_arrives(stepped, true, std::numeric_limits<std::int64_t>::max(), got), "a stepped delta to INT64_MAX steps is refused");
    check(!lane_arrives(stepped, true, -9'000'000'000'000'000'000LL, got), "and one to -9e18, where quantize stops");
    check(lane_arrives(stepped, true, 8'000'000'000'000'000'000LL, got) && got == 8e15, "8e18 steps of 1 mm arrive");
    // 54 and 62 bits over [0, 1]: the top travels as 2^bits - 1 and arrives
    for (const std::uint32_t bits : {54u, 62u}) {
        Program wide;
        wide.type = &t8;
        FieldOp w = s;
        w.code = FieldCode::Quantized;
        w.bits = bits;
        w.step = 1.0 / (std::ldexp(1.0, static_cast<int>(bits)) - 1.0);
        w.scale = 1.0 / w.step;
        wide.ops.push_back(w);
        wide.defaults.assign(8, 0);
        const double zero = 0, one = 1;
        std::uint8_t a[8], b[8];
        std::memcpy(a, &zero, 8);
        std::memcpy(b, &one, 8);
        BitWriter bw;
        encode(wide, a, b, bw);
        std::vector<std::uint8_t> bytes;
        bw.copy_to(bytes);
        BitReader r(bytes);
        std::vector<std::uint8_t> out;
        const bool ok = decode(wide, a, r, out) && out.size() >= 8;
        double top = -1;
        if (ok) std::memcpy(&top, out.data(), 8);
        std::printf("%u-bit lane over [0, 1]: decoded %d, top %.17g\n", bits, ok ? 1 : 0, top);
        check(ok && top == 1.0, "the range's top of a wide bounded lane arrives");
    }
}

// Bug: a bounded float lane finer than its float (30 bits over [0.1, 0.9]) kept NaN and a value outside its range as bits, which every
// receiver refused.
JAGE_TEST(wire_format, a_bounded_lane_finer_than_its_float_sends_only_what_its_receivers_take) {
    schema::Type t4;
    t4.size = 4;
    Program fine;
    fine.type = &t4;
    FieldOp op;
    op.code = FieldCode::Quantized;
    op.stride = 4;
    op.bits = 30;
    op.min = 0.1;
    op.step = 0.8 / (std::ldexp(1.0, 30) - 1.0);
    op.scale = 1.0 / op.step;
    fine.ops.push_back(op);
    fine.defaults.assign(4, 0);
    const float values[] = {std::numeric_limits<float>::quiet_NaN(), -5000.0f, 5000.0f};
    float got[3] = {-1, -1, -1};
    int arrived = 0;
    for (int k = 0; k < 3; ++k) {
        std::vector<std::uint8_t> image;
        capture(fine, &values[k], image);
        BitWriter w;
        encode(fine, fine.defaults.data(), image.data(), w);
        std::vector<std::uint8_t> bytes;
        w.copy_to(bytes);
        BitReader r(bytes);
        std::vector<std::uint8_t> out;
        if (!decode(fine, fine.defaults.data(), r, out) || out.size() < 4) continue;
        ++arrived;
        std::memcpy(&got[k], out.data(), 4);
    }
    std::printf("30-bit float lane over [0.1, 0.9]: %d of 3 captured values arrive (NaN %.9g, -5000 %.9g, 5000 %.9g)\n", arrived,
                static_cast<double>(got[0]), static_cast<double>(got[1]), static_cast<double>(got[2]));
    check(arrived == 3, "a captured NaN, -5000 and 5000 arrive");
    check(got[0] == 0.1f && got[1] == 0.1f && got[2] == 0.9f, "NaN and -5000 on the minimum, 5000 on the top");
}

namespace {
// A unit program of one float lane of the given kind over a default of 0.5: plain, bounded over [-1, 1] on 8 bits or stepped by 1 mm.
Program float_unit(const schema::Type& t8, FieldCode code, bool f64) {
    Program p;
    p.type = &t8;
    FieldOp op;
    op.code = code;
    op.f64 = f64;
    op.stride = f64 ? 8 : 4;
    if (code == FieldCode::Quantized) {
        op.bits = 8;
        op.min = -1;
        op.step = 2.0 / 255.0;
        op.scale = 127.5;
    } else if (code == FieldCode::Stepped) {
        op.bits = 64;
        op.step = 0.001;
        op.scale = 1000.0;
    }
    p.ops.push_back(op);
    p.defaults.assign(8, 0);
    if (f64) {
        const double half = 0.5;
        std::memcpy(p.defaults.data(), &half, 8);
    } else {
        const float half = 0.5f;
        std::memcpy(p.defaults.data(), &half, 4);
    }
    return p;
}
std::vector<std::uint8_t> value_of(bool f64, double v) {
    std::vector<std::uint8_t> out(8, 0);
    if (f64) {
        std::memcpy(out.data(), &v, 8);
    } else {
        const auto f = static_cast<float>(v);
        std::memcpy(out.data(), &f, 4);
    }
    return out;
}
void count_non_finite_lines(const core::Diagnostic& d, void* user) {
    if (d.message.find("non_finite_sent") != std::string_view::npos) ++*static_cast<int*>(user);
}
}  // namespace

// Bug: plain F32 and F64 lanes and stepped lanes that travel as bits carried NaN and the infinities to every peer, and a receiver
// took them; a non-finite quantised input lane travelled as bits. Now no kind sends one or takes one.
JAGE_TEST(wire_format, no_float_lane_kind_sends_or_takes_a_non_finite_value) {
    schema::Type t8;
    t8.size = 8;
    t8.hash = 0x5eed;
    const FieldCode codes[] = {FieldCode::F32, FieldCode::Quantized, FieldCode::Stepped};
    const double hostile[] = {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
    int sent_as_default = 0, reported = 0, refused = 0, kinds = 0;
    for (const FieldCode code : codes) {
        for (const bool f64 : {false, true}) {
            const Program p = float_unit(t8, code == FieldCode::F32 && f64 ? FieldCode::F64 : code, f64);
            ++kinds;
            std::vector<std::uint8_t> base, standard;
            const std::vector<std::uint8_t> quarter = value_of(f64, 0.25), half = value_of(f64, 0.5);
            capture(p, quarter.data(), base);
            capture(p, half.data(), standard);
            for (const double v : hostile) {
                const std::vector<std::uint8_t> raw = value_of(f64, v);
                std::vector<std::uint8_t> image;
                std::vector<NonFiniteLane> found;
                capture(p, raw.data(), image, nullptr, &found);
                if (found.size() == 1 && found[0].type == 0x5eed && found[0].lane == 0) ++reported;
                BitWriter w;
                encode(p, base.data(), image.data(), w);
                std::vector<std::uint8_t> bytes, out;
                w.copy_to(bytes);
                BitReader r(bytes);
                if (decode(p, base.data(), r, out) && std::memcmp(out.data(), standard.data(), f64 ? 8 : 4) == 0) ++sent_as_default;
                // the same value as a hostile peer writes it: the lane's bits against a zero base
                const std::vector<std::uint8_t> zero(8, 0);
                BitWriter h;
                h.bit(true);
                h.bit(true);
                if (code != FieldCode::F32) h.bit(false);
                std::int64_t delta = 0;
                if (f64) std::memcpy(&delta, raw.data(), 8);
                else {
                    std::int32_t d32 = 0;
                    std::memcpy(&d32, raw.data(), 4);
                    delta = d32;
                }
                h.packed(zigzag(delta), f64 ? 64u : 32u);
                std::vector<std::uint8_t> hb;
                h.copy_to(hb);
                BitReader hr(hb);
                if (decode_checked(p, zero.data(), hr, out) == Decoded::NonFinite) ++refused;
            }
        }
    }
    std::printf("  %d lane kinds x 3 values: %d sent as the default, %d reported, %d refused as a peer's bits\n", kinds, sent_as_default, reported, refused);
    check(sent_as_default == kinds * 3, "NaN and both infinities arrive as the lane's default would on F32, F64, bounded and stepped lanes of both widths");
    check(reported == kinds * 3, "capture reports each replaced lane with its type and ordinal");
    check(refused == kinds * 3, "a peer's NaN or infinity is refused as non-finite on every kind");
}

// The server's game writes NaN into a replicated Transform: clients get a finite position, the lane is counted every time and told once.
JAGE_TEST(wire_format, a_non_finite_ghost_field_is_sent_as_its_default_counted_and_told_once_per_lane) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    const ecs::Entity a = sw.create<scene::Transform, NetGhost>();
    sw.get<scene::Transform>(a)->position = schema::Vec3{1, 2, 3};
    for (int f = 0; f < 60; ++f) host.update(now += kFrame);
    int lines = 0;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(&count_non_finite_lines, &lines);
    const ServerStats& stats = host.server().server()->stats();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (int k = 0; k < 3; ++k) {
        sw.get<scene::Transform>(a)->position.x = nan;
        for (int f = 0; f < 10; ++f) host.update(now += kFrame);
    }
    const std::uint64_t after_x = stats.non_finite_sent;
    const int lines_x = lines;
    sw.get<scene::Transform>(a)->position.y = std::numeric_limits<float>::infinity();
    for (int f = 0; f < 10; ++f) host.update(now += kFrame);
    core::set_diagnostic_sink(before, before_user);
    ecs::World& cw = host.client(0).world();
    bool finite = false;
    ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<scene::Transform>(), ecs::type_id<NetGhost>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (const scene::Transform& t : v.get_read<scene::Transform>()) finite = std::isfinite(t.position.x) && std::isfinite(t.position.y) && t.position.z == 3;
    });
    std::printf("  NaN x written 3 times: counted %llu, told %d; then an infinite y: counted %llu, told %d\n", static_cast<unsigned long long>(after_x), lines_x,
                static_cast<unsigned long long>(stats.non_finite_sent), lines);
    check(after_x >= 3 && lines_x == 1, "every capture of the NaN lane counts, one line tells it");
    check(stats.non_finite_sent > after_x && lines == 2, "another lane of the same entity is told once more");
    check(finite, "the client's ghost holds finite values");
}

// The protocol id names the wire format: the bytes of the first snapshots of a fixed two-ghost world (a motor on the other, an owner given and taken) and of three character commands
// hash to the constant kept beside kDefaultProtocolId, so a snapshot or command format change that keeps the id fails here.
JAGE_TEST(wire_format, the_protocol_id_follows_the_snapshot_and_command_format) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        check(register_input(ecs::type_id<CharacterCommand>()), "the character command registers as an input");
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    const ecs::Entity a = sw.create<scene::Transform, physics::CharacterMotor, NetGhost>();
    sw.get<scene::Transform>(a)->position = schema::Vec3{1, 2, 3};
    const ecs::Entity b = sw.create<scene::Transform, ReplLink, NetOwner, NetGhost>();
    sw.get<ReplLink>(b)->target.id = a.id();
    sw.get<physics::CharacterMotor>(a)->ground.id = b.id();
    sw.set_enabled(b, false);
    const ecs::Entity wp_ent = sw.create<scene::WorldPosition, scene::Transform, NetGhost>();
    sw.get<scene::WorldPosition>(wp_ent)->ecef = schema::Vec3d{700000.0, 0.0, 700000.0};
    const ServerStats& stats = host.server().server()->stats();
    std::vector<std::uint8_t> bytes;
    std::uint32_t snapshots = 0;
    for (int f = 0; f < 600 && snapshots < 24; ++f) {
        const std::uint64_t n = stats.snapshots;
        now += kFrame;
        host.update(now);
        if (stats.snapshots == n) continue;
        const std::span<const std::uint8_t> s = host.server().server()->last_snapshot();
        bytes.insert(bytes.end(), s.begin(), s.end());
        ++snapshots;
        sw.get<scene::Transform>(a)->position.x += 0.25f;
        sw.get<scene::WorldPosition>(wp_ent)->ecef.x += 0.25;
        if (snapshots == 8) sw.set_enabled(b, true);
        if (snapshots == 12) sw.get<NetOwner>(b)->connection = host.client(0).client()->connection_id();
        if (snapshots == 16) sw.set_enabled(a, false);
        if (snapshots == 20) sw.get<NetOwner>(b)->connection = 0;
    }
    // and three whole command messages as the client writes them: its own ghost's character commands, each against the one before
    CharacterCommand commands[3]{};
    commands[0].y = 1;
    commands[0].yaw = 90;
    commands[1] = commands[0];
    commands[1].x = -0.5f;
    commands[1].gait = 3;
    commands[1].jump.count = 1;
    commands[2] = commands[1];
    commands[2].yaw = 271.25f;
    ClientReplication& cr = *host.client(0).client();
    ecs::World& cw = host.client(0).world();
    const ecs::Entity c = sw.create<scene::Transform, CharacterCommand, NetOwner, NetAutoCommandTarget, NetGhost>();
    sw.get<NetOwner>(c)->connection = cr.connection_id();
    std::size_t command_bytes = 0;
    std::uint32_t messages = 0;
    for (int f = 0; f < 600 && messages < 3; ++f) {
        ecs::Entity mine{};
        const std::int32_t id = sw.get_read<NetGhost>(c)->id;
        ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, true});
        q.each_chunk([&](ecs::ChunkView& v) { const auto g = v.get_read<NetGhost>(); for (std::uint32_t i = 0; i < v.count; ++i) if (id != 0 && g[i].id == id) mine = v.entities()[i]; });
        if (cw.alive(mine)) {
            if (!cw.has<CharacterCommand>(mine)) cw.add(mine, ecs::type_id<CharacterCommand>());
            if (NetCommandTarget* t = cw.get<NetCommandTarget>(cr.connection())) t->target = schema::EntityRef{mine.id()};
            *cw.get<CharacterCommand>(mine) = commands[messages];
        }
        const std::uint64_t sent = cr.stats().commands;
        now += kFrame;
        host.update(now);
        if (!cw.alive(mine) || cr.stats().commands == sent) continue;
        const std::span<const std::uint8_t> m = cr.last_commands();
        bytes.insert(bytes.end(), m.begin(), m.end());
        command_bytes += m.size();
        ++messages;
    }
    check(messages == 3, "the client sends three command messages for its own ghost");
    const std::uint64_t hash = core::fnv1a64(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    std::printf("  %u snapshots and %zu command bytes, %zu bytes, hash 0x%016llx\n", snapshots, command_bytes, bytes.size(), static_cast<unsigned long long>(hash));
    check(snapshots == 24, "the client takes 24 snapshots");
    check(hash == net::kDefaultProtocolWireHash, "the wire format changed: change the id (net::kDefaultProtocolId and kDefaultProtocolWireHash)");
}

// Runtime layer states ride every snapshot: the first snapshot sent after a change carries it, and the client applying it holds it.
JAGE_TEST(layers, a_layer_change_reaches_the_client_with_the_next_snapshot) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ClientReplication& client = *host.client(0).client();
    const std::uint8_t on[] = {2, 2, 1}, off[] = {2, 0, 0};
    server.set_layer_states(on);
    for (int f = 0; f < 600 && client.layer_states().size() != 3; ++f) host.update(now += kFrame);
    check(std::equal(client.layer_states().begin(), client.layer_states().end(), std::begin(on), std::end(on)), "the client holds the server's layer states");
    server.set_layer_states(off);
    // the snapshot in flight at the change still carries the old states; the first one sent after it carries the new
    const std::uint64_t sent = server.stats().snapshots, received = client.stats().snapshots;
    std::uint64_t applied_at = 0;
    for (int f = 0; f < 600 && applied_at == 0; ++f) {
        host.update(now += kFrame);
        if (std::equal(client.layer_states().begin(), client.layer_states().end(), std::begin(off), std::end(off))) applied_at = client.stats().snapshots - received;
    }
    std::printf("  the client holds the change after %llu snapshots applied, %llu sent\n", static_cast<unsigned long long>(applied_at), static_cast<unsigned long long>(server.stats().snapshots - sent));
    check(applied_at != 0 && server.stats().snapshots - sent == 1, "the client holds the changed states from the first snapshot sent after the change");
}

// A client follows its server's layer states (manual 41, "Client residency on the graph and layers"): the layer switched off unloads
// every resident unit of it within the client's budgets, switched on brings them back one commit a frame.
JAGE_TEST(layers, a_server_layer_toggle_reaches_the_clients_resident_units_within_its_budgets) {
    physics::link_physics_components();
    streaming::link_streaming_components();
    const jage::test::TempDir folder_tmp_1("replication-client-layers", false);
    const std::string& folder = folder_tmp_1.path();
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = scene::Distribution{3, 4, 4, 4, 12};
    spec.colliders = scene::Distribution{1, 2, 2, 2, 5};
    spec.vegetation = 6;
    scene::WorldReport report;
    scene::Project project;
    std::string error;
    if (!jobs::started()) jobs::start();
    streaming::PackResult packed;
    streaming::WorldIndex index;
    const bool made = scene::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error) &&
                      streaming::pack_world(project, "world", streaming::PackageTarget::Client, 2, packed, error) && streaming::WorldIndex::read(packed.index, index, error);
    check(made, "the layered world packs for the client");
    if (!made) { std::printf("  %s\n", error.c_str()); return; }
    check(index.unit_count() == 8, "four chunks of two layers");
    struct Files { std::vector<std::string> paths; } files;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) files.paths.push_back(streaming::packed_package_path(project, "world", streaming::PackageTarget::Client, index.unit_name(u)));
    streaming::PackageReader reader;
    reader.context = &files;
    reader.read = [](void* c, std::uint32_t unit, std::vector<std::uint8_t>& out, std::string& e) {
        const Files& f = *static_cast<const Files*>(c);
        if (unit >= f.paths.size() || !platform::read_file(f.paths[unit], out)) { e = "no package"; return false; }
        return true;
    };
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ClientReplication& client = *host.client(0).client();
    ecs::World& world = host.client(0).world();
    streaming::Residency residency;
    streaming::ResidencyProfile profile = streaming::ResidencyProfile::client();
    profile.late = streaming::LatePolicy::Wait;  // the tick is the clock here
    profile.lead_ticks = 5;
    check(residency.attach(world, index, reader, profile, error), "the client residency attaches to the client's world");
    const ecs::Entity source = world.create<scene::Transform, streaming::StreamingSource>();
    world.get<streaming::StreamingSource>(source)->linger_s = 0;
    world.get<scene::Transform>(source)->position = {64, 0, 64};
    scene::TransformSystem transforms;
    (void)transforms.update(world);
    NetTick seen{};
    std::uint64_t tick = 0, max_destroyed = 0, max_activations = 0;
    const auto frame = [&] {
        host.update(now += kFrame);
        if (client.layer_tick().valid() && !(client.layer_tick() == seen)) { seen = client.layer_tick(); (void)streaming::follow_layer_states(residency, client.layer_states()); }
        const streaming::ResidencyCounters before = residency.counters();
        residency.update(world, tick);
        residency.commit(world, tick);
        ++tick;
        max_destroyed = std::max(max_destroyed, residency.counters().destroyed - before.destroyed);
        max_activations = std::max(max_activations, residency.counters().activations - before.activations);
        platform::sleep_ns(200'000);
    };
    const auto all = [&](std::uint32_t layer, streaming::ChunkState state) {
        for (std::uint32_t c = 0; c < index.chunk_count(); ++c) if (residency.state(layer * index.chunk_count() + c) != state) return false;
        return true;
    };
    const std::uint8_t on[] = {2, 2}, off[] = {2, 0};
    server.set_layer_states(on);
    for (int f = 0; f < 3000 && !(all(0, streaming::ChunkState::Activated) && all(1, streaming::ChunkState::Activated)); ++f) frame();
    check(all(0, streaming::ChunkState::Activated) && all(1, streaming::ChunkState::Activated), "every unit of both layers is activated");
    server.set_layer_states(off);
    const std::uint64_t sent = tick;
    int frames_off = 0;
    for (; frames_off < 3000 && !all(1, streaming::ChunkState::Unloaded); ++frames_off) frame();
    check(all(1, streaming::ChunkState::Unloaded) && all(0, streaming::ChunkState::Activated), "the vegetation units unload on the client, the base stays");
    check(residency.layer_effective(1) == streaming::LayerState::Unloaded, "the client holds the server's state of the layer");
    check(max_destroyed <= profile.destroys_per_tick, "no frame destroys more than the destroy budget");
    max_activations = 0;
    server.set_layer_states(on);
    int frames_on = 0;
    for (; frames_on < 3000 && !all(1, streaming::ChunkState::Activated); ++frames_on) frame();
    check(all(1, streaming::ChunkState::Activated), "switched on, the vegetation units come back");
    check(max_activations <= profile.commits_per_tick, "no frame commits more than the commit budget");
    std::printf("  off: %d frames from the change to the last vegetation unit unloaded (sent at frame %llu), on: %d frames to the last activated, %llu layer changes taken\n", frames_off,
                static_cast<unsigned long long>(sent), frames_on, static_cast<unsigned long long>(residency.counters().layer_changes));
    (void)platform::remove_directory(folder);
}

// An enableable component's bit is ghost state: the server's toggle reaches the client's ghost without a structural change, in both directions.
JAGE_TEST(enabled, a_component_enable_bit_replicates) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 1);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity gate = sw.create<scene::Transform, ReplGate, NetGhost>();
    sw.get<ReplGate>(gate)->mode = 3;
    sw.set_component_enabled(gate, ecs::type_id<ReplGate>(), false);
    run(host, now, 1);
    const ecs::Entity cg = client.ghost_entity(sw.get_read<NetGhost>(gate)->id);
    check(cw.alive(cg) && cw.get_read<ReplGate>(cg)->mode == 3, "the ghost arrives with its value");
    check(!cw.component_enabled(cg, ecs::type_id<ReplGate>()) && cw.enabled(cg), "with the component's bit off and the entity enabled");
    const ecs::Archetype* at = cw.archetype_of(cg);
    sw.set_component_enabled(gate, ecs::type_id<ReplGate>(), true);
    run(host, now, 1);
    check(cw.component_enabled(cg, ecs::type_id<ReplGate>()) && cw.archetype_of(cg) == at, "the bit turns on in place");
    sw.set_component_enabled(gate, ecs::type_id<ReplGate>(), false);
    run(host, now, 1);
    check(!cw.component_enabled(cg, ecs::type_id<ReplGate>()), "and off again");
}

// An image taken before a reload made a component enableable reads as all on and keeps its size: every image reserves the bits.
JAGE_TEST(enabled, an_image_from_before_an_enableable_reload_reads_all_on) {
    detail::GhostType t;
    t.components = {ecs::type_id<ReplGate>()};
    t.refresh();
    JAGE_CHECK(t.enableable == 1u);
    t.enableable = 0;
    const ReplGate gate{-1};
    const void* parts[] = {&gate};
    std::vector<std::uint8_t> before;
    detail::capture_ghost(t, parts, before);
    t.refresh();
    JAGE_CHECK(before.size() >= t.header_bytes() && detail::image_disabled(t, before.data()) == 0);
    JAGE_CHECK(detail::ghost_equal(t, before.data(), before.data()));
    std::vector<std::uint8_t> after;
    detail::capture_ghost(t, parts, after, nullptr, 1u);
    JAGE_CHECK(after.size() == before.size() && detail::image_disabled(t, after.data()) == 1u && !detail::ghost_equal(t, before.data(), after.data()));
}

namespace {
// a name that hashes above Transform, so the grown part is the image's last
constexpr std::uint64_t kGrow = core::fnv1a64("ReplGrow40x");
// a replicated component of one or two int32 fields, registered as a reload would register it
void register_grow(std::uint32_t fields) {
    static std::vector<std::unique_ptr<std::int32_t[]>> defaults;
    defaults.push_back(std::make_unique<std::int32_t[]>(2));
    schema::Type t;
    t.name = "ReplGrow40x";
    t.hash = kGrow;
    t.size = 4 * fields;
    t.align = 4;
    t.is_component = true;
    t.defaults = defaults.back().get();
    for (std::uint32_t i = 0; i < fields; ++i) {
        schema::Field f;
        f.name = i == 0 ? "a" : "b";
        f.kind = schema::Kind::I32;
        f.offset = 4 * i;
        f.size = 4;
        f.replicated = true;
        t.fields.push_back(f);
    }
    schema::register_type(std::move(t));
}
// the reload's migration: every world's values go out under the old layout and come back under the new one
void relayout_grow(ecs::World& a, ecs::World& b, std::uint32_t fields) {
    ecs::ComponentStash sa, sb;
    std::string error;
    check(ecs::stash_component(a, kGrow, sa, error) && ecs::stash_component(b, kGrow, sb, error), "the component stashes");
    register_grow(fields);
    std::vector<schema::Issue> issues;
    ecs::restore_component(a, sa, issues);
    ecs::restore_component(b, sb, issues);
}
}  // namespace

// A reload that grows a replicated component drops the rings' older images on both sides: the ghost goes on from a keyframe.
JAGE_TEST(enabled, a_reload_that_grows_a_replicated_component_drops_the_old_images) {
    register_grow(1);
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    LocalHost host(sea_host(now, rules, "lan"));
    run(host, now, 1);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), kGrow, ecs::type_id<NetGhost>()};
    const ecs::Entity e = sw.create(types);
    static_cast<std::int32_t*>(sw.get(e, kGrow))[0] = 7;
    run(host, now, 1);
    const ecs::Entity cg = client.ghost_entity(sw.get_read<NetGhost>(e)->id);
    check(cw.alive(cg) && static_cast<const std::int32_t*>(cw.get_read(cg, kGrow))[0] == 7, "the ghost arrives with its value");
    relayout_grow(sw, cw, 2);
    auto* grown = static_cast<std::int32_t*>(sw.get(e, kGrow));
    grown[0] = 8;
    grown[1] = 9;
    run(host, now, 1);
    const auto* got = static_cast<const std::int32_t*>(cw.get_read(cg, kGrow));
    check(got != nullptr && got[0] == 8 && got[1] == 9, "the grown component arrives whole");
}

namespace {
// A unit program of one StringId field, as NetActor's id: the hash, and in a snapshot its text.
Program text_unit(const schema::Type& t8) {
    Program p;
    p.type = &t8;
    FieldOp op;
    op.code = FieldCode::Raw;
    op.width = 64;
    op.text = true;
    op.stride = 8;
    p.ops.push_back(op);
    p.defaults.assign(8, 0);
    return p;
}

// the pins of a_ghosts_spawn_and_keyframe_carry_its_string_ids_text
constexpr std::uint64_t kSpawnWireHash = 0xf85e9e38aa915480, kKeyframeWireHash = 0x3c98da3f780ea219;

void count_warning_lines(const core::Diagnostic& d, void* user) {
    if (d.severity != core::Severity::Warning) return;
    ++*static_cast<int*>(user);
    std::printf("    [warning] %.*s\n", static_cast<int>(d.message.size()), d.message.data());
}

std::vector<std::uint8_t> text_stream(std::uint64_t hash, std::string_view text) {
    BitWriter w;
    w.bit(true);
    w.write(hash, 64);
    w.varint(text.size());
    w.bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    std::vector<std::uint8_t> bytes;
    w.copy_to(bytes);
    return bytes;
}
}  // namespace

// A client in another process reads another player's NetActor id: a snapshot carries a StringId's text after its hash.
JAGE_TEST(wire_format, a_snapshot_carries_a_string_ids_text_and_an_event_its_hash_alone) {
    schema::Type t8;
    t8.size = 8;
    t8.hash = 0x7e47;
    const Program p = text_unit(t8);
    const std::string_view sent = "player-12-wire-text";
    const schema::StringId id = schema::intern(sent);
    std::vector<std::uint8_t> image(8);
    std::memcpy(image.data(), &id.hash, 8);
    BitWriter snapshot, event;
    encode(p, nullptr, image.data(), snapshot, nullptr, Audience::Other);
    encode(p, nullptr, image.data(), event, nullptr, Audience::All);
    std::printf("  a StringId of %zu bytes: %zu bits in a snapshot, %zu in an event\n", sent.size(), snapshot.bits(), event.bits());
    check(snapshot.bits() == event.bits() + 8 + 8 * sent.size(), "the snapshot adds the text's byte count and its bytes");
    check(event.bits() == 1 + 64, "an event keeps the change bit and the hash");

    const std::string_view learnt = "player-12-learnt-on-the-wire";
    const std::uint64_t hash = core::fnv1a64(learnt);
    check(schema::intern_text(schema::StringId{hash}).empty(), "the text is unknown before");
    const std::vector<std::uint8_t> bytes = text_stream(hash, learnt);
    BitReader r(bytes);
    std::vector<std::uint8_t> out;
    check(decode(p, nullptr, r, out, Audience::Other), "the snapshot decodes");
    std::uint64_t got = 0;
    std::memcpy(&got, out.data(), 8);
    check(got == hash && schema::intern_text(schema::StringId{hash}) == learnt, "the receiver reads the id's text under its hash");

    const std::uint64_t other = core::fnv1a64("player-13-never-sent");
    const std::vector<std::uint8_t> wrong = text_stream(other, "player-14-a-text-of-another-hash");
    BitReader wr(wrong);
    check(decode(p, nullptr, wr, out, Audience::Other) && schema::intern_text(schema::StringId{other}).empty(), "a text under another hash is not kept");

    const std::string longer(kMaxSnapshotText + 1, 'x');
    const std::vector<std::uint8_t> overlong = text_stream(core::fnv1a64(longer), longer);
    BitReader lr(overlong);
    check(!decode(p, nullptr, lr, out, Audience::Other), "a text over 64 bytes is malformed");
}

// What a snapshot's text may do on a client: never more than 64 bytes, valid UTF-8 only, never another text under a hash this
// process holds, at most the cap of learnt texts; the process's own text wins over a learnt one. Each refusal counts, warned once.
JAGE_TEST(wire_format, a_snapshot_text_never_replaces_a_known_one_and_stays_within_its_bounds) {
    schema::Type t8;
    t8.size = 8;
    t8.hash = 0x7e48;
    const Program p = text_unit(t8);
    std::vector<std::uint8_t> out;
    int warnings = 0;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(&count_warning_lines, &warnings);
    const SnapshotTextCounts at_start = snapshot_text_counts();
    auto receive = [&](std::uint64_t hash, std::string_view text) {
        const std::vector<std::uint8_t> bytes = text_stream(hash, text);
        BitReader r(bytes);
        return decode(p, nullptr, r, out, Audience::Other);
    };

    const std::string invalid = "player-\xC0\xAF-overlong";
    for (int i = 0; i < 2; ++i) check(receive(core::fnv1a64(invalid), invalid), "a text that is no UTF-8 decodes");
    check(schema::intern_text(schema::StringId{core::fnv1a64(invalid)}).empty(), "and is not kept");

    const std::uint64_t planted = core::fnv1a64("player-15-wire");
    check(schema::intern_under(planted, "player-15-first"), "this process holds a text under the hash");
    for (int i = 0; i < 2; ++i) check(receive(planted, "player-15-wire"), "another text under that hash decodes");
    check(schema::intern_text(schema::StringId{planted}) == "player-15-first", "and the first text stays");

    schema::set_learnt_cap(0);
    const std::string_view capped = "player-16-past-the-cap";
    check(receive(core::fnv1a64(capped), capped), "a text past the cap decodes");
    check(schema::intern_text(schema::StringId{core::fnv1a64(capped)}).empty(), "and is not kept");
    schema::set_learnt_cap(schema::kMaxLearntTexts);

    const std::uint64_t collided = core::fnv1a64("player-17-own");
    check(schema::learn_text(collided, "player-17-sent-by-a-server") == schema::Learnt::Added, "a server's text is learnt");
    check(schema::intern("player-17-own").hash == collided && schema::intern_text(schema::StringId{collided}) == "player-17-own",
          "this process's own text of the hash wins over the learnt one");

    const std::string long_id(kMaxSnapshotText + 1, 'y');
    const schema::StringId too_long = schema::intern(long_id);
    std::vector<std::uint8_t> image(8);
    std::memcpy(image.data(), &too_long.hash, 8);
    BitWriter a, b;
    encode(p, nullptr, image.data(), a, nullptr, Audience::Other);
    encode(p, nullptr, image.data(), b, nullptr, Audience::Other);
    check(a.bits() == 1 + 64 + 8, "a text over 64 bytes goes as its hash and a byte count of 0");
    core::set_diagnostic_sink(before, before_user);

    const SnapshotTextCounts n = snapshot_text_counts();
    std::printf("  refused: %llu not UTF-8, %llu another text, %llu past the cap; %llu sent as hashes alone; %d warnings\n",
                static_cast<unsigned long long>(n.not_utf8 - at_start.not_utf8), static_cast<unsigned long long>(n.mismatch - at_start.mismatch),
                static_cast<unsigned long long>(n.full - at_start.full), static_cast<unsigned long long>(n.too_long - at_start.too_long), warnings);
    check(n.not_utf8 - at_start.not_utf8 == 2 && n.mismatch - at_start.mismatch == 2 && n.full - at_start.full == 1 && n.too_long - at_start.too_long == 2,
          "every refusal counts");
    check(warnings == 5, "each kind is warned once, the learnt text that gave way once");
}

// The bytes of a ghost with a StringId as a client of another process gets them: its spawn and a keyframe carry the id's text.
JAGE_TEST(wire_format, a_ghosts_spawn_and_keyframe_carry_its_string_ids_text) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.keyframe_ticks = 0;  // every record after the spawn goes whole
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    const ecs::Entity a = sw.create<scene::Transform, NetActor, NetGhost>();
    const std::string_view id = "player-12-keyframed";
    sw.get<NetActor>(a)->id = schema::intern(id);
    const ServerStats& stats = host.server().server()->stats();
    std::vector<std::uint8_t> spawn, keyframe;
    for (int f = 0; f < 1200 && keyframe.empty(); ++f) {
        const std::uint64_t n = stats.snapshots, k = stats.keyframes;
        now += kFrame;
        host.update(now);
        if (stats.snapshots == n) continue;
        const std::span<const std::uint8_t> last = host.server().server()->last_snapshot();
        // one snapshot in this update, so the newest is the one that counted
        if (spawn.empty() && stats.spawns != 0) spawn.assign(last.begin(), last.end());
        else if (!spawn.empty() && stats.snapshots == n + 1 && stats.keyframes != k) keyframe.assign(last.begin(), last.end());
        sw.get<scene::Transform>(a)->position.x += 0.25f;
    }
    const auto carries = [&](const std::vector<std::uint8_t>& bytes) {
        for (std::size_t at = 0; at + 8 * id.size() <= 8 * bytes.size(); ++at) {
            BitReader r(bytes);
            for (std::size_t i = 0; i < at; ++i) (void)r.bit();
            std::string got(id.size(), '\0');
            if (r.bytes(std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(got.data()), got.size())) && got == id) return true;
        }
        return false;
    };
    const auto hash = [](const std::vector<std::uint8_t>& bytes) { return core::fnv1a64(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())); };
    std::printf("  spawn %zu bytes, hash 0x%016llx; keyframe %zu bytes, hash 0x%016llx\n", spawn.size(), static_cast<unsigned long long>(hash(spawn)), keyframe.size(),
                static_cast<unsigned long long>(hash(keyframe)));
    check(!keyframe.empty(), "a keyframe went out");
    check(carries(spawn) && carries(keyframe), "the spawn and the keyframe carry the id's text");
    check(hash(spawn) == kSpawnWireHash && hash(keyframe) == kKeyframeWireHash, "the spawn and keyframe bytes changed: change the protocol id");
}

struct ReplHugeNames {
    schema::StringId s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11, s12, s13, s14, s15;
};
JAGE_COMPONENT(ReplHugeNames, 1) {
    b.internal();
    JAGE_FIELD(s0).replicated(); JAGE_FIELD(s1).replicated(); JAGE_FIELD(s2).replicated(); JAGE_FIELD(s3).replicated();
    JAGE_FIELD(s4).replicated(); JAGE_FIELD(s5).replicated(); JAGE_FIELD(s6).replicated(); JAGE_FIELD(s7).replicated();
    JAGE_FIELD(s8).replicated(); JAGE_FIELD(s9).replicated(); JAGE_FIELD(s10).replicated(); JAGE_FIELD(s11).replicated();
    JAGE_FIELD(s12).replicated(); JAGE_FIELD(s13).replicated(); JAGE_FIELD(s14).replicated(); JAGE_FIELD(s15).replicated();
}

// A ghost whose spawn record exceeds one datagram is told once, not starved in silence.
JAGE_TEST(wire_format, a_ghost_that_fits_no_snapshot_is_told_once) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.snapshot_bytes = 128;  // the least NetSendSettings takes
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    int warnings = 0;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(&count_warning_lines, &warnings);
    std::size_t client_huge = 0;
    {
        LocalHost host(o);
        ecs::World& sw = host.server().world();
        const ecs::Entity a = sw.create<scene::Transform, ReplHugeNames, NetGhost>();
        ReplHugeNames* huge = sw.get<ReplHugeNames>(a);
        schema::StringId* fields[16] = {&huge->s0, &huge->s1, &huge->s2, &huge->s3, &huge->s4, &huge->s5, &huge->s6, &huge->s7,
                                        &huge->s8, &huge->s9, &huge->s10, &huge->s11, &huge->s12, &huge->s13, &huge->s14, &huge->s15};
        for (int i = 0; i < 16; ++i) *fields[i] = schema::intern(std::string(kMaxSnapshotText, static_cast<char>('a' + i)));
        for (int f = 0; f < 120; ++f) host.update(now += kFrame);
        ecs::World& cw = host.client(0).world();
        ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<ReplHugeNames>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) client_huge += v.count;
    }
    core::set_diagnostic_sink(before, before_user);
    check(warnings == 1 && client_huge == 0, "one Warning names the ghost whose record exceeds one datagram");
}

// Spawn and keyframe records above snapshot_bytes send alone up to one datagram, with debt capping every 30-send window.
JAGE_TEST(wire_format, oversized_spawn_and_keyframe_send_alone_within_window_budget) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.snapshot_bytes = 128;
    o.server.history = 4;
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    int warnings = 0;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(&count_warning_lines, &warnings);
    {
        LocalHost host(o);
        ecs::World& sw = host.server().world();
        const ecs::Entity a = sw.create<scene::Transform, ReplNames, NetGhost>();
        ReplNames* names = sw.get<ReplNames>(a);
        const std::string p_str(kMaxSnapshotText, 'p');
        const std::string q_str(kMaxSnapshotText, 'q');
        const std::string r_str(kMaxSnapshotText, 'r');
        const std::string updated_p(kMaxSnapshotText, 'x');
        names->first = schema::intern(p_str);
        names->second = schema::intern(q_str);
        names->third = schema::intern(r_str);
        // spawn (253 bytes > 128 snapshot_bytes) reaches client cleanly with 0 warnings
        for (int f = 0; f < 60; ++f) host.update(now += kFrame);
        ecs::World& cw = host.client(0).world();
        auto read_first = [&]() -> std::string {
            ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<ReplNames>()}, {}, {}, {}, false});
            for (ecs::ChunkView& v : q.chunks()) {
                const auto span = v.get_read<ReplNames>();
                if (v.count > 0) return std::string(schema::intern_text(span[0].first));
            }
            return {};
        };
        check(read_first() == p_str, "253-byte spawn reached client at snapshot_bytes 128");
        // overflow the server's history ring without client acks to force a 253-byte keyframe
        const std::uint64_t kf_before = host.server().server()->stats().keyframes;
        for (int m = 0; m < 16; ++m) {
            std::string step_str(kMaxSnapshotText, static_cast<char>('a' + m));
            sw.get<ReplNames>(a)->first = schema::intern(m == 15 ? updated_p : step_str);
            host.server().update(now += 2 * kFrame);
        }
        for (int f = 0; f < 60; ++f) host.update(now += kFrame);
        check(host.server().server()->stats().keyframes > kf_before, "lost baseline forced an oversized keyframe");
        check(read_first() == updated_p, "oversized keyframe reached client at snapshot_bytes 128");
    }
    // 30-send sliding window cap and runtime NetSendSettings.snapshot_bytes
    {
        LocalHostOptions ro = o;
        ro.server.snapshot_bytes = 1150;
        LocalHost host(ro);
        ecs::World& sw = host.server().world();
        // lower snapshot_bytes to 128 at runtime via NetSendSettings
        for (int f = 0; f < 10; ++f) host.update(now += kFrame);
        ecs::Query sq(sw, ecs::QueryDesc{{ecs::type_id<NetSendSettings>()}, {}, {}, {}, false});
        bool wrote_settings = false;
        for (ecs::ChunkView& v : sq.chunks()) {
            auto ss = v.get<NetSendSettings>();
            if (v.count > 0) { ss[0].snapshot_bytes = 128; wrote_settings = true; }
        }
        check(wrote_settings, "NetSendSettings singleton found on server");
        host.update(now += kFrame);
        // spawn 12 oversized ghosts (253 bytes each) + 2 continuously moving small ghosts to saturate the 128-byte cap
        for (int g = 0; g < 12; ++g) {
            const ecs::Entity e = sw.create<scene::Transform, ReplNames, NetGhost>();
            ReplNames* n = sw.get<ReplNames>(e);
            n->first = schema::intern(std::string(kMaxSnapshotText, static_cast<char>('A' + g)));
            n->second = schema::intern(std::string(kMaxSnapshotText, static_cast<char>('a' + g)));
            n->third = schema::intern(std::string(kMaxSnapshotText, static_cast<char>('0' + (g % 10))));
        }
        const ecs::Entity mover0 = sw.create<scene::Transform, NetGhost>();
        const ecs::Entity mover1 = sw.create<scene::Transform, NetGhost>();
        std::vector<std::size_t> snap_sizes;
        std::uint64_t prev_snaps = host.server().server()->stats().snapshots;
        for (int f = 0; f < 160; ++f) {
            sw.get<scene::Transform>(mover0)->position.x += 0.25f;
            sw.get<scene::Transform>(mover1)->position.z -= 0.25f;
            host.update(now += kFrame);
            const auto& st = host.server().server()->stats();
            if (st.snapshots > prev_snaps) {
                snap_sizes.push_back(host.server().server()->last_snapshot().size());
                prev_snaps = st.snapshots;
            }
        }
        check(snap_sizes.size() >= 60, "collected at least 60 snapshots after runtime cap change");
        const std::size_t window_cap = 30 * 128 + net::kMaxDatagram;
        std::size_t peak_window = 0;
        for (std::size_t i = 0; i + 30 <= snap_sizes.size(); ++i) {
            std::size_t sum = 0;
            for (std::size_t j = 0; j < 30; ++j) sum += snap_sizes[i + j];
            if (sum > peak_window) peak_window = sum;
        }
        ecs::World& cw = host.client(0).world();
        std::size_t client_big = 0, client_total = 0;
        {
            ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<ReplNames>()}, {}, {}, {}, false});
            for (ecs::ChunkView& v : q.chunks()) client_big += v.count;
        }
        {
            ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {}, {}, {}, false});
            for (ecs::ChunkView& v : q.chunks()) client_total += v.count;
        }
        std::printf("  oversized solo window: %zu snapshots, peak 30-send window %zu / %zu bytes, client ghosts %zu (%zu oversized)\n",
                    snap_sizes.size(), peak_window, window_cap, client_total, client_big);
        check(client_big == 12 && client_total >= 14, "all 12 oversized and 2 normal ghosts reached client under runtime snapshot_bytes 128");
        check(peak_window <= window_cap, "every 30-send window stayed within 30 * snapshot_bytes + kMaxDatagram");
    }
    core::set_diagnostic_sink(before, before_user);
    check(warnings == 0, "no warnings for oversized records within one datagram");
}

// A carrier near the client goes first into every snapshot, so a lone send that waited for an empty one never came.
JAGE_TEST(wire_format, an_oversized_spawn_arrives_beside_a_moving_carrier) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.snapshot_bytes = 128;
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    const ecs::Entity deck = sw.create<scene::Transform, NetCarrier, NetGhost>();
    const auto sail = [&](int frames) {
        for (int f = 0; f < frames; ++f) {
            sw.get<scene::Transform>(deck)->position.x += 0.1f;
            host.update(now += kFrame);
        }
    };
    const auto received = [&](ecs::TypeId type) {
        std::size_t n = 0;
        ecs::Query q(cw, ecs::QueryDesc{{type}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) n += v.count;
        return n;
    };
    sail(60);
    check(received(ecs::type_id<NetGhost>()) == 1, "the carrier is on the client");
    ReplNames* names = sw.get<ReplNames>(sw.create<scene::Transform, ReplNames, NetGhost>());
    names->first = schema::intern(std::string(kMaxSnapshotText, 'u'));
    names->second = schema::intern(std::string(kMaxSnapshotText, 'v'));
    names->third = schema::intern(std::string(kMaxSnapshotText, 'w'));
    sail(60);
    check(received(ecs::type_id<ReplNames>()) == 1, "a 253-byte spawn arrives at snapshot_bytes 128 while a carrier moves in every snapshot");
}

struct ReplVisualMeshTag { static constexpr std::string_view name = "mesh"; };
struct ReplVisualMatTag { static constexpr std::string_view name = "material"; };
struct ReplVisualRefs {
    schema::AssetRef<ReplVisualMeshTag> mesh{};
    schema::AssetRef<ReplVisualMatTag> material{};
    schema::AssetRef<ReplVisualMatTag> project_material{};
};
JAGE_COMPONENT(ReplVisualRefs, 1) {
    b.internal();
    JAGE_FIELD(mesh).replicated();
    JAGE_FIELD(material).replicated();
    JAGE_FIELD(project_material).replicated();
}

// Script-local render handles never cross replication snapshots; clients receive 0 while project asset ids replicate intact.
JAGE_TEST(wire_format, script_local_asset_ids_replicate_as_zero_while_project_ids_travel_intact) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    int warnings = 0;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(&count_warning_lines, &warnings);
    std::uint64_t server_mesh = 0, client_mesh = 99, client_mat = 99, client_project = 0;
    bool found_client_ghost = false;
    {
        LocalHost host(o);
        ecs::World& sw = host.server().world();
        const ecs::Entity s_ent = sw.create<scene::Transform, ReplVisualRefs, NetGhost>();
        ReplVisualRefs* sv = sw.get<ReplVisualRefs>(s_ent);
        sv->mesh.id = core::script_local_id(41);
        sv->material.id = core::script_local_id(42);
        sv->project_material.id = 0x000000000000abcdULL;
        for (int f = 0; f < 60; ++f) host.update(now += kFrame);
        server_mesh = sw.get_read<ReplVisualRefs>(s_ent)->mesh.id;
        ecs::World& cw = host.client(0).world();
        ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<ReplVisualRefs>()}, {}, {}, {}, true});
        for (ecs::ChunkView& v : q.chunks()) {
            const auto cv = v.get_read<ReplVisualRefs>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                found_client_ghost = true;
                client_mesh = cv[i].mesh.id;
                client_mat = cv[i].material.id;
                client_project = cv[i].project_material.id;
            }
        }
    }
    core::set_diagnostic_sink(before, before_user);
    check(found_client_ghost && server_mesh == core::script_local_id(41), "server keeps its local mesh handle and ghost reached client");
    check(client_mesh == 0 && client_mat == 0 && client_project == 0x000000000000abcdULL, "client receives 0 for script-local ids and exact project asset id");
    check(warnings == 0, "no warnings emitted across replication of script-local ids");
}

#define JAGE_REPL_COMPACT_COMP(N)                                                                 \
    struct ReplCompact##N {                                                                       \
        std::uint8_t value = 0;                                                                   \
    };                                                                                            \
    JAGE_COMPONENT(ReplCompact##N, 1) {                                                           \
        b.internal();                                                                             \
        JAGE_FIELD(value).replicated();                                                           \
    }

JAGE_REPL_COMPACT_COMP(00)
JAGE_REPL_COMPACT_COMP(01)
JAGE_REPL_COMPACT_COMP(02)
JAGE_REPL_COMPACT_COMP(03)
JAGE_REPL_COMPACT_COMP(04)
JAGE_REPL_COMPACT_COMP(05)
JAGE_REPL_COMPACT_COMP(06)
JAGE_REPL_COMPACT_COMP(07)
JAGE_REPL_COMPACT_COMP(08)
JAGE_REPL_COMPACT_COMP(09)
JAGE_REPL_COMPACT_COMP(10)
JAGE_REPL_COMPACT_COMP(11)
JAGE_REPL_COMPACT_COMP(12)
JAGE_REPL_COMPACT_COMP(13)
JAGE_REPL_COMPACT_COMP(14)
JAGE_REPL_COMPACT_COMP(15)
JAGE_REPL_COMPACT_COMP(16)
JAGE_REPL_COMPACT_COMP(17)
JAGE_REPL_COMPACT_COMP(18)

struct ReplCompact19 {
    float frac = 0;
};
JAGE_COMPONENT(ReplCompact19, 1) {
    b.internal();
    JAGE_FIELD(frac).replicated().range(0, 100).quantize(0, 100, 10);
}

#undef JAGE_REPL_COMPACT_COMP

// An update of a 20-component ghost with one component changed costs at most 12 bits before the component's own bits,
// and a client without its baseline reads past every update form (including bounded quantized deltas) to the exact bit.
JAGE_TEST(wire_format, compact_update_header_for_twenty_components_and_stale_parse) {
    using detail::GhostType;
    using detail::capture_ghost;
    using detail::decode_ghost;
    using detail::encode_ghost;
    using detail::ghost_equal;
    using detail::image_part;

    const std::vector<std::uint64_t> comps = {
        ecs::type_id<ReplCompact00>(), ecs::type_id<ReplCompact01>(), ecs::type_id<ReplCompact02>(), ecs::type_id<ReplCompact03>(),
        ecs::type_id<ReplCompact04>(), ecs::type_id<ReplCompact05>(), ecs::type_id<ReplCompact06>(), ecs::type_id<ReplCompact07>(),
        ecs::type_id<ReplCompact08>(), ecs::type_id<ReplCompact09>(), ecs::type_id<ReplCompact10>(), ecs::type_id<ReplCompact11>(),
        ecs::type_id<ReplCompact12>(), ecs::type_id<ReplCompact13>(), ecs::type_id<ReplCompact14>(), ecs::type_id<ReplCompact15>(),
        ecs::type_id<ReplCompact16>(), ecs::type_id<ReplCompact17>(), ecs::type_id<ReplCompact18>(), ecs::type_id<ReplCompact19>(),
    };
    GhostType gt;
    gt.name = "compact20";
    gt.components = comps;
    gt.refresh();
    check(gt.count() == 20, "ghost type holds 20 replicated components");

    std::uint8_t vals[19];
    for (std::uint8_t& v : vals) v = 1;
    ReplCompact19 qbase{50.0f};
    const void* ptrs[20];
    for (int i = 0; i < 19; ++i) ptrs[i] = &vals[i];
    ptrs[19] = &qbase;

    std::vector<std::uint8_t> base, now1, now0, now2, now5, now_pres, now_q;
    capture_ghost(gt, ptrs, base);
    now0 = base;

    vals[13] = 2;
    capture_ghost(gt, ptrs, now1);
    vals[13] = 1;

    vals[2] = 7;
    vals[17] = 9;
    capture_ghost(gt, ptrs, now2);
    vals[2] = 1;
    vals[17] = 1;

    for (int idx : {0, 4, 8, 12, 16}) vals[idx] = 5;
    capture_ghost(gt, ptrs, now5);
    for (int idx : {0, 4, 8, 12, 16}) vals[idx] = 1;

    ptrs[7] = nullptr;
    vals[3] = 4;
    capture_ghost(gt, ptrs, now_pres);
    ptrs[7] = &vals[7];
    vals[3] = 1;

    // Bounded quantized float drops from 50 to 10 (delta -40 would underflow against default 0 on parse_only).
    ReplCompact19 qnow{10.0f};
    ptrs[19] = &qnow;
    capture_ghost(gt, ptrs, now_q);
    ptrs[19] = &qbase;

    BitWriter w1, comp13;
    encode_ghost(gt, base.data(), now1.data(), w1, nullptr, Audience::Other);
    encode(*gt.programs[13], image_part(base.data(), 13), image_part(now1.data(), 13), comp13, nullptr, Audience::Other);
    const std::size_t header_bits = w1.bits() - comp13.bits();
    std::printf("  20-component update (1 changed): total %zu bits, component %zu bits, header %zu bits\n", w1.bits(), comp13.bits(), header_bits);
    check(header_bits <= 12, "update of 20 replicated components with 1 changed costs at most 12 bits before the component's own bits");

    const auto check_roundtrip_and_stale = [&](const char* label, const std::uint8_t* b, const std::vector<std::uint8_t>& n, bool test_stale) {
        BitWriter w;
        encode_ghost(gt, b, n.data(), w, nullptr, Audience::Other);
        w.write(0xa55au, 16);
        std::vector<std::uint8_t> bytes;
        w.copy_to(bytes);
        {
            BitReader r(bytes);
            std::vector<std::uint8_t> decoded;
            const bool ok = decode_ghost(gt, b, r, decoded, Audience::Other, false);
            const std::uint64_t sentinel = r.read(16);
            check(ok && r.ok() && sentinel == 0xa55au && ghost_equal(gt, n.data(), decoded.data()), label);
        }
        if (test_stale) {
            BitReader r(bytes);
            std::vector<std::uint8_t> skipped;
            const bool ok = decode_ghost(gt, nullptr, r, skipped, Audience::Other, true);
            const std::uint64_t sentinel = r.read(16);
            check(ok && r.ok() && sentinel == 0xa55au, std::string(label) + " (stale parse_only stops on exact bit)");
        }
    };
    check_roundtrip_and_stale("spawn/keyframe (base null)", nullptr, base, false);
    check_roundtrip_and_stale("0 changed", base.data(), now0, true);
    check_roundtrip_and_stale("1 changed", base.data(), now1, true);
    check_roundtrip_and_stale("2 changed", base.data(), now2, true);
    check_roundtrip_and_stale("5 changed (dense)", base.data(), now5, true);
    check_roundtrip_and_stale("presence changed", base.data(), now_pres, true);
    check_roundtrip_and_stale("bounded quantized delta underflow on stale", base.data(), now_q, true);

    // headers no server writes, with bits enough behind them: refused with the baseline, and by a client that reads past
    const auto refused = [&](const char* label, bool past, auto header) {
        BitWriter w;
        header(w);
        for (int i = 0; i < 8; ++i) w.write(0, 64);
        std::vector<std::uint8_t> bytes, decoded;
        w.copy_to(bytes);
        BitReader r(bytes);
        check(!decode_ghost(gt, base.data(), r, decoded, Audience::Other, false), label);
        BitReader without(bytes);
        if (past) check(!decode_ghost(gt, nullptr, without, decoded, Audience::Other, true), std::string(label) + " (without the baseline)");
    };
    const auto sparse = [](BitWriter& w, std::initializer_list<std::uint32_t> indices) {
        w.bit(false);  // the presence as in the baseline
        w.bit(false);  // a sparse set
        for (std::size_t i = 0; i < indices.size(); ++i) w.bit(true);
        w.bit(false);
        for (const std::uint32_t i : indices) w.write(i, 5);
    };
    refused("a set of more components than the type has", true, [&](BitWriter& w) {
        w.bit(false);
        w.bit(false);
        for (int i = 0; i < 21; ++i) w.bit(true);
        w.bit(false);
    });
    refused("a set that goes back", true, [&](BitWriter& w) { sparse(w, {5, 3}); });
    refused("a set that names a component twice", true, [&](BitWriter& w) { sparse(w, {4, 4}); });
    refused("a component the type does not have", true, [&](BitWriter& w) { sparse(w, {25}); });
    refused("a change of a component that is not there", false, [&](BitWriter& w) {
        w.bit(true);
        w.write(0xfffffu & ~(1u << 7), 20);
        w.bit(true);
        w.write(1u << 7, 20);
    });
}

struct ReplForms {
    schema::Buffer<std::int32_t> items{};
    schema::StringId tag{};
    std::int32_t mine = 0;
};
JAGE_COMPONENT(ReplForms, 1) {
    b.internal();
    b.enableable();
    JAGE_FIELD(items).replicated();
    JAGE_FIELD(tag).replicated();
    JAGE_FIELD(mine).owner_only();
}

// A buffer that grows or shrinks, a text, an owner's field and an enable bit: with the baseline the update is whole, without it a client
// reads to its last bit, the owner and the others.
JAGE_TEST(wire_format, a_client_without_the_baseline_reads_past_buffers_texts_owner_fields_and_enable_bits) {
    detail::GhostType gt;
    gt.name = "forms";
    gt.components = {ecs::type_id<ReplForms>(), ecs::type_id<ReplGate>(), ecs::type_id<ReplCompact00>()};
    gt.refresh();
    const auto forms = [](std::initializer_list<std::int32_t> items, std::string_view tag, std::int32_t mine) {
        ReplForms f;
        for (const std::int32_t i : items) f.items.push_back(i);
        f.tag = schema::intern(tag);
        f.mine = mine;
        return f;
    };
    ReplGate gate;
    ReplCompact00 small;
    const auto image = [&](const ReplForms& f, std::uint64_t disabled) {
        const void* parts[] = {&f, &gate, &small};
        std::vector<std::uint8_t> out;
        detail::capture_ghost(gt, parts, out, nullptr, disabled);
        return out;
    };
    const std::vector<std::uint8_t> base = image(forms({1, 2}, "forms-first", 1), 0);
    const struct { const char* what; std::vector<std::uint8_t> now; } updates[] = {
        {"nothing", base},
        {"a buffer that grew", image(forms({1, 2, 3, 4, 5}, "forms-first", 1), 0)},
        {"a buffer that shrank", image(forms({}, "forms-first", 1), 0)},
        {"a text", image(forms({1, 2}, "forms-second-with-a-longer-text", 1), 0)},
        {"an owner's field", image(forms({1, 2}, "forms-first", 7), 0)},
        {"an enable bit", image(forms({1, 2}, "forms-first", 1), 1)},
        {"all of them", image(forms({9}, "forms-third", 8), 3)},
    };
    for (const auto& [what, now] : updates)
        for (const Audience to : {Audience::Owner, Audience::Other}) {
            BitWriter w;
            detail::encode_ghost(gt, base.data(), now.data(), w, nullptr, to);
            w.write(0xa55au, 16);
            std::vector<std::uint8_t> bytes, decoded;
            w.copy_to(bytes);
            BitReader with(bytes), without(bytes);
            check(detail::decode_ghost(gt, base.data(), with, decoded, to, false) && with.read(16) == 0xa55au, std::string(what) + ": read against the baseline");
            if (to == Audience::Owner) check(detail::ghost_equal(gt, now.data(), decoded.data()), std::string(what) + ": the owner has it whole");
            check(detail::decode_ghost(gt, nullptr, without, decoded, to, true) && without.read(16) == 0xa55au, std::string(what) + ": read past without the baseline");
        }
}

// End-to-end: a snapshot carrying a stale update (lost baseline) for a 20-component ghost followed by a live ghost
// reads past the stale record, counts stale == 1, malformed == 0, and still applies the following ghost.
JAGE_TEST(wire_format, stale_update_of_compact_ghost_counts_stale_and_applies_next_ghost) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    const ecs::Entity a = sw.create<ReplCompact00, ReplCompact01, ReplCompact02, ReplCompact03, ReplCompact04, ReplCompact05, ReplCompact06, ReplCompact07,
                                    ReplCompact08, ReplCompact09, ReplCompact10, ReplCompact11, ReplCompact12, ReplCompact13, ReplCompact14, ReplCompact15,
                                    ReplCompact16, ReplCompact17, ReplCompact18, ReplCompact19, NetGhost>();
    const ecs::Entity b = sw.create<scene::Transform, NetGhost>();
    sw.get<ReplCompact19>(a)->frac = 50.0f;
    sw.get<scene::Transform>(b)->position = schema::Vec3{1, 0, 0};
    for (int f = 0; f < 40; ++f) host.update(now += kFrame);
    ClientReplication& client = *host.client(0).client();
    const std::int32_t id_a = sw.get_read<NetGhost>(a)->id;
    const std::int32_t id_b = sw.get_read<NetGhost>(b)->id;
    check(id_a > 0 && id_b > id_a && client.ghost_entity(id_a).valid() && client.ghost_entity(id_b).valid(), "both ghosts spawned on client");

    // Mutate both ghosts so the server emits a snapshot updating both a (20 components) and b (Transform).
    sw.get<ReplCompact13>(a)->value = 9;
    sw.get<ReplCompact19>(a)->frac = 10.0f;
    sw.get<scene::Transform>(b)->position = schema::Vec3{42, 0, 0};
    const std::uint64_t snaps0 = host.server().server()->stats().snapshots;
    for (int f = 0; f < 20 && host.server().server()->stats().snapshots == snaps0; ++f) host.update(now += kFrame);
    check(host.server().server()->stats().snapshots > snaps0, "server sent an update snapshot");

    // Trigger a genuine lost baseline on the client by re-registering ReplCompact13 (drops a's received ring on client).
    schema::register_declared<ReplCompact13>("ReplCompact13", 2, true, [](schema::Builder<ReplCompact13>& builder) {
        builder.internal();
        builder.field("value", &ReplCompact13::value).replicated();
    });
    sw.get<ReplCompact13>(a)->value = 11;
    sw.get<scene::Transform>(b)->position = schema::Vec3{99, 0, 0};
    // Run enough frames for the client to drop a's ring, receive a stale delta (or keyframe recovery), and apply b = 99.
    for (int f = 0; f < 40; ++f) host.update(now += kFrame);
    const ecs::Entity cb = client.ghost_entity(id_b);
    const float bx = cb.valid() && host.client(0).world().has<scene::Transform>(cb) ? host.client(0).world().get_read<scene::Transform>(cb)->position.x : -1.0f;
    std::printf("  after baseline drop: client stale=%llu malformed=%llu ghostB.x=%.1f\n",
                static_cast<unsigned long long>(client.stats().stale), static_cast<unsigned long long>(client.stats().malformed), static_cast<double>(bx));
    check(client.stats().stale >= 1 && client.stats().malformed == 0 && std::fabs(bx - 99.0f) < 0.1f, "client counts stale, stays uncorrupted, and applies ghost B");
}
