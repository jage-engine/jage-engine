// Code of the server alone: a hosting provider and a script service, in `jage` and in the server's player, never in a client.
#include <string>
#include <string_view>

#include "jage/core/probes.hpp"
#include "jage/persist/hosting.hpp"
#include "jage/persist/hosted_server.hpp"
#include "jage/replication/session.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/service.hpp"

struct FixtureTide {
    double height = 1;
};
JAGE_COMPONENT(FixtureTide, 1) { JAGE_FIELD(height).doc("metres"); }

namespace {

constexpr std::string_view kKeys[] = {"fixture_greeting"};

bool attach(jage::replication::Session& server, const jage::core::json::Value& settings, std::string& error) {
    jage::persist::OpenServerConfig config;
    config.name = settings.find("fixture_greeting") != nullptr ? "fixture" : "";
    return jage::persist::attach_open_server(server, std::move(config), error) != nullptr;
}

std::uint32_t greet(jage::scripting::TextOutput out, JageWorld*, const char*, std::uint32_t) { return out.copy("{\"ok\": true, \"module\": \"fixture\"}"); }

// a hosted server runs the module's provider under its name, and without the name its setting is refused with the owner's
bool hosts_under_its_name() {
    using jage::core::json::Object;
    using jage::core::json::Value;
    jage::replication::SessionOptions options;
    options.role = jage::replication::NetRole::Server;
    std::string error;
    jage::replication::Session unnamed(options);
    if (jage::persist::attach_hosted(unnamed, Value(Object{{"fixture_greeting", Value("hello")}}), error) || error.find("belongs to the hosting provider fixture") == error.npos) return false;
    jage::replication::Session named(options);
    return jage::persist::attach_hosted(named, Value(Object{{"provider", Value("fixture")}, {"fixture_greeting", Value("hello")}}), error) && jage::persist::HostedServer::of(named.world()) != nullptr &&
           jage::scripting::script_service_registry.find("fixture") != nullptr;
}

}  // namespace

JAGE_HOSTING_PROVIDER("fixture", kKeys, &attach);
JAGE_SCRIPT_SERVICE("fixture", "answers with the module's name", &greet);
JAGE_TEST_SCENE_PROBE("fixture-server", "fixture", &hosts_under_its_name);
