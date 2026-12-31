// Code of the client alone: the client's player and `jage` hold it, no server does.
#include "fixture_module.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/schema/schema.hpp"

struct FixtureWake {
    double width = 1;
};
JAGE_COMPONENT(FixtureWake, 1) { JAGE_FIELD(width).doc("metres"); }

namespace {

bool draws_the_wake() {
    jage::core::emit(jage::core::Severity::Info, "fixture", "the fixture's client part draws its wake");
    return jage_fixture::engine_identity_is_visible();
}

}  // namespace

JAGE_TEST_SCENE_PROBE("fixture-client", "fixture", &draws_the_wake);
