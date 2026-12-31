#pragma once
#include <cstdint>
#include <string_view>

#include "jage/replication/session.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The harbour, persistence's test scene (manual 33): a ship per player with a cargo hold and a purse that trades change, two markets
// and a clock with records of their own.
namespace jage::persist {

struct HarbourHelm {
    float turn = 0;
    float throttle = 0;
};
struct HarbourShip {
    float heading = 0;
    float speed = 0;
};
// Version 2: a hold per good. Version 1 held one good's tons; its saves migrate into goods[0].
struct HarbourCargo {
    std::uint32_t goods[4] = {0, 0, 0, 0};
    std::int32_t gold = 100;
};
// A client buys (tons above 0) or sells a good for its own ship at the harbour's price, from and to the quay's market.
struct HarbourTrade {
    std::uint32_t good = 0;
    std::int32_t tons = 0;
};

// A client gives tons of a good from its own ship to the ship of another character.
struct HarbourGive {
    std::uint32_t good = 0;
    std::int32_t tons = 0;
    std::uint64_t to = 0;
};
// A client throws tons of a good overboard: a crate floats where its ship is.
struct HarbourDrop {
    std::uint32_t good = 0;
    std::int32_t tons = 0;
};
// A client fires on the ship of another character: it sinks its cargo, which floats in a crate.
struct HarbourFire {
    std::uint64_t at = 0;
};
enum class HarbourReason : std::uint32_t { Unconfirmed = 1, TheirsUnconfirmed = 2 };  // the sender's ship, the other one
// To the sender of a trade, a gift or a drop that waits for the service to confirm a ship (ZoneUnconfirmed): nothing moved.
struct HarbourRefused {
    std::uint32_t why = 0;  // HarbourReason
};
// A ship shot while the service had not confirmed it: its cargo floats once it has. Saved with the ship.
struct HarbourSunk {};
// Cargo afloat, server only.
struct HarbourCrate {
    std::uint32_t goods[4] = {0, 0, 0, 0};
    std::int32_t gold = 0;
};
// A market of the harbour, a server ghost every client sees: its HarbourCargo is its stock and its till.
struct HarbourMarket {
    std::uint32_t berth = 0;  // kHarbourQuay takes the trades, kHarbourPier none
};
// The harbour's clock: the server's steps since the world began, a server ghost every client sees.
struct HarbourClock {
    std::uint64_t ticks = 0;
};
constexpr std::int32_t kHarbourPrice = 2;
constexpr std::uint32_t kHarbourQuay = 0, kHarbourPier = 1;
constexpr std::uint32_t kHarbourStock = 1000;  // tons of each good a market opens with

void install_harbour(replication::Session& session);
// The ship the connection with this id owns on the server, or the client's own ship.
[[nodiscard]] ecs::Entity harbour_ship(replication::Session& session, std::int32_t connection = 0);
// A ship the server spawns from the harbour's ghost prefab, owned by `owner` (0: the server).
[[nodiscard]] ecs::Entity spawn_harbour_ship(replication::Session& server, std::int32_t owner = 0);
// A market the server spawns at a berth with its opening stock, tagged with a world record key unless `key` is empty.
[[nodiscard]] ecs::Entity spawn_harbour_market(replication::Session& server, std::uint32_t berth, std::string_view key);
// The market at a berth, or the clock, on the server or a client; none before it is there.
[[nodiscard]] ecs::Entity harbour_market(replication::Session& session, std::uint32_t berth);
[[nodiscard]] ecs::Entity harbour_clock(replication::Session& session);

}  // namespace jage::persist

JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourHelm, "HarbourHelm");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourShip, "HarbourShip");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourCargo, "HarbourCargo");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourTrade, "HarbourTrade");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourGive, "HarbourGive");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourDrop, "HarbourDrop");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourFire, "HarbourFire");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourRefused, "HarbourRefused");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourSunk, "HarbourSunk");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourCrate, "HarbourCrate");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourMarket, "HarbourMarket");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::HarbourClock, "HarbourClock");

JAGE_FP_STRICT_END
