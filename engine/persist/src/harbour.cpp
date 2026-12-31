// The harbour: persistence's test scene of ships with cargo and gold, trades and a helm (manual 33).
#include "jage/persist/harbour.hpp"

#include <climits>
#include <cstring>
#include <cmath>
#include <memory>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/persist/server_events.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/scene/components.hpp"

namespace jage::persist {
namespace {

constexpr std::string_view kShip = "harbour.ship", kMarket = "harbour.market", kClock = "harbour.clock";

std::uint64_t ghost_type(std::string_view name) { return core::fnv1a64(name) & ~(std::uint64_t{1} << 63); }

struct HarbourState {
    replication::Session* session = nullptr;
    std::unique_ptr<ecs::Query> ships, helms, crews, sunk, markets, clocks;
};

// The quay's stock and till, null while it has none.
HarbourCargo* quay_stock(HarbourState& s) {
    HarbourCargo* found = nullptr;
    s.markets->each_chunk([&](ecs::ChunkView& v) {
        const auto m = v.get_read<HarbourMarket>();
        for (std::uint32_t i = 0; i < v.count && found == nullptr; ++i)
            if (m[i].berth == kHarbourQuay) found = &v.get<HarbourCargo>()[i];
    });
    return found;
}

void sail(ecs::World&, const sim::Tick& tick, void* user) {
    auto& s = *static_cast<HarbourState*>(user);
    const float dt = static_cast<float>(tick.dt);
    s.ships->each_chunk([&](ecs::ChunkView& v) {
        const auto helms = v.get_read<HarbourHelm>();
        auto ships = v.get<HarbourShip>();
        auto tr = v.get<scene::Transform>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            ships[i].heading += helms[i].turn * dt;
            ships[i].speed = helms[i].throttle * 8.0f;
            tr[i].position.x += static_cast<float>(jage::core::detmath::sin(static_cast<double>(ships[i].heading))) * ships[i].speed * dt;
            tr[i].position.z += static_cast<float>(jage::core::detmath::cos(static_cast<double>(ships[i].heading))) * ships[i].speed * dt;
            tr[i].rotation = schema::Quat{0, static_cast<float>(jage::core::detmath::sin(static_cast<double>(ships[i].heading * 0.5f))), 0, static_cast<float>(jage::core::detmath::cos(static_cast<double>(ships[i].heading * 0.5f)))};
        }
    });
}

// The cargo of the sender's own ship (its command target); a disabled ship is out of play.
HarbourCargo* own_cargo(ecs::World& w, ecs::Entity connection, ecs::Entity* ship_out = nullptr) {
    const replication::NetCommandTarget* target = w.get_read<replication::NetCommandTarget>(connection);
    const ecs::Entity ship = target != nullptr ? ecs::Entity::from_id(target->target.id) : ecs::Entity{};
    if (!w.alive(ship) || !w.enabled(ship)) return nullptr;
    if (ship_out != nullptr) *ship_out = ship;
    return w.get<HarbourCargo>(ship);
}

// The cargo of a character's ship in play (enabled), null when it has none.
HarbourCargo* cargo_of(HarbourState& s, std::uint64_t character, ecs::Entity* ship_out = nullptr) {
    HarbourCargo* found = nullptr;
    s.crews->each_chunk([&](ecs::ChunkView& v) {
        const auto pa = v.get_read<PersistentActor>();
        auto cargo = v.get<HarbourCargo>();
        for (std::uint32_t i = 0; i < v.count && found == nullptr; ++i)
            if (v.enabled(i) && pa[i].character == character) {
                found = &cargo[i];
                if (ship_out != nullptr) *ship_out = v.entities()[i];
            }
    });
    return found;
}

void float_crate(ecs::World& w, ecs::Entity ship, const HarbourCrate& c) {
    const ecs::Entity crate = w.create<scene::Transform, HarbourCrate, ZoneChunkObject>();
    if (const scene::Transform* t = w.get_read<scene::Transform>(ship)) w.get<scene::Transform>(crate)->position = t->position;
    *w.get<HarbourCrate>(crate) = c;
}

// The whole hold and purse of a ship into a crate where it is.
void sink(ecs::World& w, ecs::Entity ship) {
    HarbourCargo* hold = w.get<HarbourCargo>(ship);
    if (hold == nullptr) return;
    HarbourCrate crate;
    for (int i = 0; i < 4; ++i) crate.goods[i] = hold->goods[i];
    crate.gold = hold->gold;
    *hold = HarbourCargo{{0, 0, 0, 0}, 0};
    float_crate(w, ship, crate);
}

// Whether goods may leave or reach the ship: not while the service may hold its character elsewhere. The sender is told why.
bool may_move(ecs::World& w, HarbourState& s, ecs::Entity connection, ecs::Entity ship, HarbourReason why) {
    if (!w.has<ZoneUnconfirmed>(ship)) return true;
    (void)s.session->server()->send(HarbourRefused{static_cast<std::uint32_t>(why)}, connection, true);
    return false;
}

template <typename T> bool read(const replication::ReceivedEvent& e, T& out) {
    if (e.type != ecs::type_id<T>() || e.value.size() < sizeof(T)) return false;
    std::memcpy(&out, e.value.data(), sizeof out);
    return true;
}

// Server: a trade moves goods and gold between the sender's own ship and the quay's market; a gift, a drop and a shot move cargo between
// ships and crates; none makes or loses any. The clock advances a step.
void trade(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<HarbourState*>(user);
    replication::ServerReplication* server = s.session->server();
    s.clocks->each_chunk([&](ecs::ChunkView& v) {
        auto c = v.get<HarbourClock>();
        for (std::uint32_t i = 0; i < v.count; ++i) ++c[i].ticks;
    });
    // the loot of ships shot while the service had not confirmed them
    std::vector<ecs::Entity> confirmed;
    s.sunk->each_chunk([&](ecs::ChunkView& v) { for (std::uint32_t i = 0; i < v.count; ++i) if (v.enabled(i)) confirmed.push_back(v.entities()[i]); });
    for (const ecs::Entity ship : confirmed) {
        w.remove(ship, ecs::type_id<HarbourSunk>());
        sink(w, ship);
    }
    for (const replication::ReceivedEvent& e : server->received()) {
        HarbourTrade t;
        HarbourGive g;
        HarbourDrop d;
        HarbourFire f;
        if (read(e, t)) {
            ecs::Entity ship{};
            HarbourCargo* c = own_cargo(w, e.connection, &ship);
            HarbourCargo* m = quay_stock(s);
            if (c == nullptr || m == nullptr || t.good >= 4 || !may_move(w, s, e.connection, ship, HarbourReason::Unconfirmed)) continue;
            const std::int64_t tons = t.tons;
            const std::int32_t price = static_cast<std::int32_t>((tons < 0 ? -tons : tons) * kHarbourPrice);
            const std::uint32_t moved = static_cast<std::uint32_t>(tons < 0 ? -tons : tons);
            if (tons > 0 && c->gold >= price && m->goods[t.good] >= moved) {
                c->goods[t.good] += moved;
                m->goods[t.good] -= moved;
                c->gold -= price;
                m->gold += price;
            }
            if (tons < 0 && c->goods[t.good] >= moved && m->gold >= price) {
                c->goods[t.good] -= moved;
                m->goods[t.good] += moved;
                c->gold += price;
                m->gold -= price;
            }
        } else if (read(e, g)) {
            ecs::Entity from_ship{};
            HarbourCargo* from = own_cargo(w, e.connection, &from_ship);
            ecs::Entity to_ship{};
            HarbourCargo* to = cargo_of(s, g.to, &to_ship);
            if (from == nullptr || to == nullptr || to_ship == from_ship || g.good >= 4 || g.tons <= 0 || from->goods[g.good] < static_cast<std::uint32_t>(g.tons)) continue;
            if (!may_move(w, s, e.connection, from_ship, HarbourReason::Unconfirmed) || !may_move(w, s, e.connection, to_ship, HarbourReason::TheirsUnconfirmed)) continue;
            from->goods[g.good] -= static_cast<std::uint32_t>(g.tons);
            to->goods[g.good] += static_cast<std::uint32_t>(g.tons);
        } else if (read(e, d)) {
            ecs::Entity ship{};
            HarbourCargo* c = own_cargo(w, e.connection, &ship);
            if (c == nullptr || d.good >= 4 || d.tons <= 0 || c->goods[d.good] < static_cast<std::uint32_t>(d.tons)) continue;
            if (!may_move(w, s, e.connection, ship, HarbourReason::Unconfirmed)) continue;
            c->goods[d.good] -= static_cast<std::uint32_t>(d.tons);
            HarbourCrate crate;
            crate.goods[d.good] = static_cast<std::uint32_t>(d.tons);
            float_crate(w, ship, crate);
        } else if (read(e, f)) {
            ecs::Entity shooter{}, target{};
            if (own_cargo(w, e.connection, &shooter) == nullptr) continue;
            if (cargo_of(s, f.at, &target) == nullptr || target == shooter) continue;
            if (!w.has<ZoneUnconfirmed>(target)) sink(w, target);
            else if (!w.has<HarbourSunk>(target)) w.add(target, ecs::type_id<HarbourSunk>());
        }
    }
}

ecs::Entity make_ship(ecs::World& w) {
    return w.create<scene::Transform, HarbourShip, HarbourHelm, HarbourCargo, replication::NetActor, replication::NetAutoCommandTarget, replication::NetOwner>();
}

}  // namespace

void install_harbour(replication::Session& session) {
    ecs::World& w = session.world();
    if (!replication::register_input(ecs::type_id<HarbourHelm>())) return;  // the refusal names the type
    auto state = std::make_shared<HarbourState>();
    state->session = &session;
    state->crews = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<HarbourCargo>(), ecs::type_id<PersistentActor>()}, {}, {}, {}, false});
    state->sunk = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<HarbourSunk>(), ecs::type_id<HarbourCargo>()}, {ecs::type_id<ZoneUnconfirmed>()}, {}, {}, false});
    state->ships = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<HarbourShip>(), ecs::type_id<HarbourHelm>(), ecs::type_id<scene::Transform>(), ecs::type_id<replication::Simulated>()}, {}, {}, {}, false});
    state->markets = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<HarbourMarket>(), ecs::type_id<HarbourCargo>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, false});
    state->clocks = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<HarbourClock>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, false});
    replication::GhostConfig ship;
    ship.name = std::string(kShip);
    ship.mode = replication::NetGhostMode::OwnerPredicted;
    const ecs::Entity prefab = make_ship(w);
    replication::GhostConfig market;
    market.name = std::string(kMarket);
    market.always_relevant = true;
    const ecs::Entity market_prefab = w.create<HarbourMarket, HarbourCargo>();
    replication::GhostConfig clock;
    clock.name = std::string(kClock);
    clock.always_relevant = true;
    const ecs::Entity clock_prefab = w.create<HarbourClock>();
    sim::Simulation& sim = session.simulation();
    sim::System s = sim::declared("harbour.sail");
    s.main = &sail;
    s.user = state.get();
    (void)sim.add(std::move(s));
    if (replication::ServerReplication* server = session.server()) {
        (void)server->register_prefab(prefab, ship);
        (void)server->register_prefab(market_prefab, market);
        (void)server->register_prefab(clock_prefab, clock);
        (void)replication::host(session, session.name());
        // the world a host may keep: spawned before it attaches, so each gets its stored record there
        (void)spawn_harbour_market(session, kHarbourQuay, "market/quay");
        (void)spawn_harbour_market(session, kHarbourPier, "market/pier");
        const ecs::Entity c = server->spawn(ghost_type(kClock), 0);
        if (w.alive(c)) {
            w.add(c, ecs::type_id<ZoneRecord>());
            w.get<ZoneRecord>(c)->key = schema::intern("clock");
        }
        const ecs::Entity holder = w.create<replication::NetPlayerPrefab>();
        w.get<replication::NetPlayerPrefab>(holder)->prefab = schema::EntityRef{prefab.id()};
        sim::System t = sim::declared("harbour.trade");
        t.main = &trade;
        t.user = state.get();
        (void)sim.add(std::move(t));
    } else if (replication::ClientReplication* client = session.client()) {
        (void)client->register_prefab(prefab, ship);
        (void)client->register_prefab(market_prefab, market);
        (void)client->register_prefab(clock_prefab, clock);
        (void)replication::join(session);
    }
    session.attach(std::move(state));
}

ecs::Entity harbour_ship(replication::Session& session, std::int32_t connection) {
    ecs::World& w = session.world();
    ecs::Entity found{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<HarbourShip>(), ecs::type_id<replication::NetOwner>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto o = v.get_read<replication::NetOwner>();
        for (std::uint32_t i = 0; i < v.count && found.id() == 0; ++i) {
            const bool mine = session.server() != nullptr ? o[i].connection == connection : w.has<replication::NetOwnedLocally>(v.entities()[i]);
            if (mine) found = v.entities()[i];
        }
    });
    return found;
}

ecs::Entity spawn_harbour_ship(replication::Session& server, std::int32_t owner) {
    replication::ServerReplication* r = server.server();
    return r != nullptr ? r->spawn(ghost_type(kShip), owner) : ecs::Entity{};
}

ecs::Entity spawn_harbour_market(replication::Session& server, std::uint32_t berth, std::string_view key) {
    replication::ServerReplication* r = server.server();
    ecs::World& w = server.world();
    const ecs::Entity m = r != nullptr ? r->spawn(ghost_type(kMarket), 0) : ecs::Entity{};
    if (!w.alive(m)) return m;
    w.get<HarbourMarket>(m)->berth = berth;
    *w.get<HarbourCargo>(m) = HarbourCargo{{kHarbourStock, kHarbourStock, kHarbourStock, kHarbourStock}, 0};
    if (!key.empty()) {
        w.add(m, ecs::type_id<ZoneRecord>());
        w.get<ZoneRecord>(m)->key = schema::intern(key);
    }
    return m;
}

ecs::Entity harbour_market(replication::Session& session, std::uint32_t berth) {
    ecs::Entity found{};
    ecs::Query q(session.world(), ecs::QueryDesc{{ecs::type_id<HarbourMarket>(), ecs::type_id<HarbourCargo>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto m = v.get_read<HarbourMarket>();
        for (std::uint32_t i = 0; i < v.count && found.id() == 0; ++i) if (m[i].berth == berth) found = v.entities()[i];
    });
    return found;
}

ecs::Entity harbour_clock(replication::Session& session) {
    ecs::Entity found{};
    ecs::Query q(session.world(), ecs::QueryDesc{{ecs::type_id<HarbourClock>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && found.id() == 0) found = v.entities()[0]; });
    return found;
}

}  // namespace jage::persist

using HarbourHelm = jage::persist::HarbourHelm;
using HarbourShip = jage::persist::HarbourShip;
using HarbourCargo = jage::persist::HarbourCargo;
using HarbourTrade = jage::persist::HarbourTrade;
using HarbourGive = jage::persist::HarbourGive;
using HarbourDrop = jage::persist::HarbourDrop;
using HarbourFire = jage::persist::HarbourFire;
using HarbourRefused = jage::persist::HarbourRefused;
using HarbourSunk = jage::persist::HarbourSunk;
using HarbourCrate = jage::persist::HarbourCrate;
using HarbourMarket = jage::persist::HarbourMarket;
using HarbourClock = jage::persist::HarbourClock;

JAGE_COMPONENT_IMPL(HarbourHelm, 1) {
    b.internal();
    JAGE_FIELD(turn).doc("radians per second");
    JAGE_FIELD(throttle).range(0, 1);
}
JAGE_COMPONENT_IMPL(HarbourShip, 1) {
    b.internal();
    JAGE_FIELD(heading).predicted().quantize_step(0.0001);
    JAGE_FIELD(speed).predicted().quantize_step(0.001);
}
JAGE_COMPONENT_IMPL(HarbourCargo, 2) {
    b.internal();
    JAGE_FIELD(goods).replicated().doc("tons of each of four goods");
    JAGE_FIELD(gold).replicated();
}
JAGE_MIGRATION(HarbourCargo, 1)(jage::core::json::Value& o) {
    const jage::core::json::Value* tons = o.find("tons");
    const std::int64_t t = tons != nullptr ? tons->as_int() : 0;
    jage::core::json::Array goods{jage::core::json::Value(t), jage::core::json::Value(0), jage::core::json::Value(0), jage::core::json::Value(0)};
    std::erase_if(o.as_object(), [](const auto& kv) { return kv.first == "tons"; });
    o.set("goods", jage::core::json::Value(std::move(goods)));
}
JAGE_EVENT_IMPL(HarbourTrade, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(good);
    JAGE_FIELD(tons);
}
JAGE_EVENT_IMPL(HarbourGive, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(good);
    JAGE_FIELD(tons);
    JAGE_FIELD(to).doc("the character whose ship receives");
}
JAGE_EVENT_IMPL(HarbourDrop, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(good);
    JAGE_FIELD(tons);
}
JAGE_EVENT_IMPL(HarbourFire, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(at).doc("the character whose ship is hit");
}
JAGE_EVENT_IMPL(HarbourRefused, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ServerToClients);
    JAGE_FIELD(why).doc("the ship the service has not confirmed: 1 the sender's, 2 the other one");
}
JAGE_COMPONENT_IMPL(HarbourSunk, 1) { b.internal(); }
JAGE_COMPONENT_IMPL(HarbourCrate, 1) {
    b.internal();
    JAGE_FIELD(goods).doc("tons of each of four goods");
    JAGE_FIELD(gold);
}
JAGE_COMPONENT_IMPL(HarbourMarket, 1) {
    b.internal();
    JAGE_FIELD(berth).replicated().doc("0 the quay, which takes the trades; 1 the pier");
}
JAGE_COMPONENT_IMPL(HarbourClock, 1) {
    b.internal();
    JAGE_FIELD(ticks).replicated().doc("the server's steps since the world began");
}
JAGE_SYSTEM("harbour.sail", "persist") {
    s.group(jage::schema::SystemGroup::Predicted).writes<HarbourShip, jage::scene::Transform>().reads<HarbourHelm>().doc("the harbour scene: ships sail on their helm");
    s.internal();
}
JAGE_SYSTEM("harbour.trade", "persist") {
    s.group(jage::schema::SystemGroup::Simulation).writes<HarbourCargo, HarbourCrate, HarbourClock, HarbourSunk>().doc("the harbour scene: trades with the quay's market, gifts, drops and shots move a client's cargo; the clock advances a step");
    s.internal();
}
