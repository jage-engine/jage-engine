#pragma once
#include "../../rhi/tests/forwarding_device.hpp"

namespace jage::rendergraph::testing {

// Every fourth span arrives at its fence, the others one or two frames later.
class LateSpans final : public rhi::testing::ForwardingDevice {
public:
    explicit LateSpans(bool gap = false) : ForwardingDevice(make_device(), "late-spans"), caps_(ForwardingDevice::capabilities()), gap_(gap) {
        caps_.frame_gpu_span = true;
    }
    const rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    std::uint32_t frames_in_flight() const noexcept override { return 2; }
    std::uint64_t frame_index() const noexcept override { return kOffset + ForwardingDevice::frame_index(); }
    bool frame_gpu_span_empty(std::uint64_t frame) const override { return gap_ && frame == kOffset + 1; }
    bool frame_gpu_span(std::uint64_t frame, std::uint64_t& ns) const override {
        const auto f = frame - kOffset;
        const auto delay = gap_ ? (f == 0 ? 1u : 0u) : (f % 4 == 0 ? 0u : f % 4 == 1 ? 2u : 1u);
        ns = 0;
        if (frame_gpu_span_empty(frame) || frame_index() < frame + frames_in_flight() + delay) return false;
        ns = 9'000'000 + f;
        return true;
    }

private:
    static std::unique_ptr<rhi::Device> make_device() {
        rhi::DeviceDesc desc;
        desc.backend = rhi::Backend::Null;
        desc.prefer_native = false;
        return rhi::create_device(desc);
    }
    static constexpr std::uint64_t kOffset = 12;
    rhi::Capabilities caps_;
    bool gap_;
};

}  // namespace jage::rendergraph::testing
