#include "jage/core/version.hpp"
#include "jage/test/test.hpp"

namespace jage_fixture {
int consumer_sees_the_engine() noexcept;
}  // namespace jage_fixture

JAGE_TEST(fixture, module_identity_through_a_private_link) {
    JAGE_CHECK(jage_fixture::consumer_sees_the_engine() == 1);
    bool found = false;
    for (const jage::core::ModuleIdentity& m : jage::core::modules()) found = found || (m.name == "fixture" && m.version == "0.0.1");
    JAGE_CHECK(found);
}
