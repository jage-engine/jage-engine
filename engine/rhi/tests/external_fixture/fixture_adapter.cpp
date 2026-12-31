// The fixture platform's adapter (rhi.external_platform), registered before the first adapter query.
#include "jage/core/probes.hpp"
#include "jage/platform/adapter.hpp"

namespace {
jage::platform::CapabilityInfo fixture_query(jage::platform::Capability c) {
    if (c == jage::platform::Capability::Windowing) return {false, "fixture", "the fixture platform has no display"};
    return {false, "fixture", "the fixture platform carries no services"};
}
bool probe_fixture_platform() { return jage::platform::adapter().backend == "fixture"; }
}  // namespace

void jage_fixture_register_adapter() {
    jage::platform::register_adapter(jage::platform::Adapter{
        jage::platform::AdapterInfo{jage::platform::PlatformId::External, "Fixture", "fixture", "", true, false, 1.0f}, &fixture_query});
}

JAGE_TEST_SCENE_PROBE("fixture-platform", "platform", &probe_fixture_platform);
