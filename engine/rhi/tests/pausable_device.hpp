#pragma once

#include <atomic>
#include <chrono>
#include <thread>

#include "forwarding_device.hpp"
#include "jage/test/timing.hpp"
#if defined(__APPLE__)
#include "../src/metal/metal_faults.hpp"
#endif

namespace jage::rhi::testing {

// Keep the native device's shader format in both the simulated pause and Metal's injected failure.
class PausableDevice : public ForwardingDevice {
public:
    PausableDevice(std::unique_ptr<Device> inner, Capabilities caps) : ForwardingDevice(std::move(inner), "pause"), native_(std::move(caps)) {}
    const Capabilities& capabilities() const noexcept override { return native_; }

    void pause(bool inject) {
        if (!inject) { paused_ = true; return; }
#if defined(__APPLE__)
        const auto before = gpu_pauses().count;
        metal_faults::fail_list_submits(1, metal_faults::ListFailure::Recovery);
        wait(QueueType::Graphics, submit(QueueType::Graphics, {}));
        for (const test::HangDeadline deadline; deadline.open() && gpu_pauses().count == before;) std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
    }
    // Let a synchronous caller see a finite pause without depending on another thread's timing.
    void pause_for_checks(std::uint32_t count) {
        resume_at_ = asked.load() + count;
        paused_ = true;
    }
    void resume() { paused_ = false; resume_at_ = 0; }
    bool takes_work() override {
        const bool paused = paused_.load();
        if (paused && ++asked == resume_at_) resume();
        return !paused && ForwardingDevice::takes_work();
    }
    std::uint64_t submit(QueueType q, std::span<CommandList* const> lists) override {
        if (!paused_) return ForwardingDevice::submit(q, lists);
        ++refused_;
        return submitted_value(q);
    }
    std::uint64_t refused_submits() const noexcept override { return refused_ + ForwardingDevice::refused_submits(); }
    std::atomic<std::uint32_t> asked{0};

private:
    Capabilities native_;
    std::atomic<bool> paused_{false};
    std::atomic<std::uint32_t> resume_at_{0};
    std::atomic<std::uint64_t> refused_{0};
};

}  // namespace jage::rhi::testing
