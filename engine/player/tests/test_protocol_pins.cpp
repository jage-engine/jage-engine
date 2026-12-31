#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "jage/player/player.hpp"
#include "jage/replication/replication.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace {

// A new value is a deliberate wire change: clients and servers of the two values refuse each other (manual 27).
constexpr std::uint64_t kEvents = 0xc1c36571132e21a0ull;
constexpr std::uint64_t kComponents = 0xdf0b13a90e15b9aeull;

std::string hex(std::uint64_t v) {
    char t[19];
    std::snprintf(t, sizeof t, "0x%016llx", static_cast<unsigned long long>(v));
    return t;
}

}  // namespace

JAGE_TEST(protocol_pins, the_engines_events_and_components_keep_their_hashes) {
    volatile auto entry = &jage::player::main_entry;
    JAGE_CHECK(entry != nullptr);
    const jage::replication::NetProtocolVersion v = jage::replication::protocol_version(0);
    jage::test::check(v.events == kEvents, "the protocol version's events part is " + hex(v.events) + ", pinned " + hex(kEvents));
    jage::test::check(v.components == kComponents, "the protocol version's components part is " + hex(v.components) + ", pinned " + hex(kComponents));
}

JAGE_TEST(protocol_pins, the_players_link_registers_every_hosted_server_type) {
    for (const std::string_view name : {"NetByte", "LiveEdit", "GmEdit", "ZoneHandover", "ZoneHandoverRefused", "ZoneRefusal", "ZoneNotice", "ZoneRelease", "ClientRelease",
                                        "HarbourShip", "HarbourCargo", "HarbourMarket", "HarbourClock", "HarbourTrade", "HarbourGive", "HarbourDrop", "HarbourFire", "HarbourRefused", "HarbourSunk"})
        jage::test::check(jage::schema::find_type(name) != nullptr, "the player's link registers " + std::string(name));
}
