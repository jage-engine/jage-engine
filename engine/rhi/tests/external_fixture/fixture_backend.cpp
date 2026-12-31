// The fixture platform's RHI backend (rhi.external_platform), registered as the build's native backend.
#include "common/device_base.hpp"
#include "forwarding_device.hpp"
#include "jage/core/diagnostics.hpp"

namespace {
class FixtureDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    using ForwardingDevice::ForwardingDevice;
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& desc) override {
        if (jage::rhi::external_faults::take_refuse_next_graphics_pipeline()) {
            jage::rhi::note_pipeline_failure();
            const std::string tag = desc.name.empty() ? std::string("create_graphics_pipeline") : "create_graphics_pipeline " + std::string(desc.name);
            jage::core::emit(jage::core::Severity::Error, "rhi", tag + ": fixtureCreateGraphicsPipeline failed: forced refusal (-1)");
            return {};
        }
        return ForwardingDevice::create_graphics_pipeline(desc);
    }
};

std::unique_ptr<jage::rhi::Device> create_fixture_device(const jage::rhi::DeviceDesc& desc) {
    jage::rhi::DeviceDesc inner = desc;
    inner.backend = jage::rhi::Backend::Null;
    inner.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> d = jage::rhi::create_device(inner);
    return d != nullptr ? std::make_unique<FixtureDevice>(std::move(d), "fixture") : nullptr;
}
}  // namespace

void jage_fixture_register_backend() {
    jage::rhi::register_external_backend(jage::rhi::ExternalBackendDesc{"fixture", &create_fixture_device, true});
}
