// A module's native types on the wire need the statement NETWORK_TYPES of its jage_module() (manual 27, "Protocol version").
#include <string>

#include "jage/core/version.hpp"
#include "jage/replication/replication.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

#undef JAGE_SCHEMA_MODULE
#define JAGE_SCHEMA_MODULE "still"
struct StillStone { float weight = 1; };
JAGE_COMPONENT(StillStone, 1) { b.internal(); JAGE_FIELD(weight); }
#undef JAGE_SCHEMA_MODULE
#define JAGE_SCHEMA_MODULE "loud"
struct LoudHorn { float volume = 1; };
JAGE_COMPONENT(LoudHorn, 1) { b.internal(); JAGE_FIELD(volume).replicated(); }
#undef JAGE_SCHEMA_PLACE
#define JAGE_SCHEMA_PLACE Server
struct LoudGong { float volume = 1; };
JAGE_EVENT(LoudGong, 1) { b.internal(); b.route(jage::schema::EventRoute::ServerToClients); JAGE_FIELD(volume); }

JAGE_TEST(module_types, a_networked_type_of_a_module_needs_the_statement) {
    using jage::core::ModuleIdentity;
    using jage::replication::unstated_network_type;
    const ModuleIdentity still{"still", "1.0.0", "c"}, loud{"loud", "1.0.0", "c"}, stated{"loud", "1.0.0", "c", true};
    JAGE_CHECK(unstated_network_type({}).empty());
    JAGE_CHECK(unstated_network_type({&still, 1}).empty());
    // LoudGong stands in a server library: the statement does not help it
    const std::string gong = unstated_network_type({&stated, 1});
    JAGE_CHECK(gong.starts_with("the module loud declares LoudGong, ") && gong.find("SERVER_LIBRARIES") != gong.npos);
    JAGE_CHECK(unstated_network_type(*jage::schema::find_type("LoudHorn"), {&stated, 1}).empty());
    const ModuleIdentity both[] = {still, loud};
    JAGE_CHECK(!unstated_network_type(both).empty());
    const std::string why = unstated_network_type(*jage::schema::find_type("LoudHorn"), both);
    JAGE_CHECK(why.starts_with("the module loud declares LoudHorn, ") && why.find("NETWORK_TYPES") != why.npos);
}
