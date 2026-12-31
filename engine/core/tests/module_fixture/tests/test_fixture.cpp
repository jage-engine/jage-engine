#include "fixture_module.hpp"
#include "jage/core/version.hpp"
#include "jage/test/test.hpp"

JAGE_TEST(fixture, module_tests_run_on_jage_test_alone) {
    JAGE_CHECK(jage_fixture::engine_identity_is_visible());
    JAGE_CHECK(jage::core::version_string().starts_with(jage::core::version_name()) && jage::core::version_string().ends_with(jage::core::build_commit()));
}

JAGE_TEST(fixture, module_identity_in_an_ordinary_link) {
    bool found = false;
    for (const jage::core::ModuleIdentity& m : jage::core::modules()) found = found || (m.name == "fixture" && m.version == "0.0.1" && !m.commit.empty());
    JAGE_CHECK(found);
}
