#pragma once
#include <mutex>

#include "jage/audio/device.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/thread.hpp"

namespace jage::audio::detail {

struct StreamTime {
    std::int64_t now_ns = 0, written = 0, position = 0, presentation_ns = 0;
    std::int32_t xruns = 0;
    bool timestamp_valid = false;
    std::int64_t estimated_output_ns = 0;
};

class CallbackDevice;
class CallbackStream {
public:
    virtual ~CallbackStream() = default;
    virtual bool open(const DeviceDesc& desc, CallbackDevice& callback, DeviceInfo& info, std::string& error) = 0;
    virtual bool start(std::string& error) = 0;
    // Teardown runs outside callbacks, in this order; close joins any remaining callbacks.
    virtual void request_stop() noexcept = 0;
    virtual void wait_stopped() noexcept = 0;
    virtual void close() noexcept = 0;
};

class CallbackDevice final : public Device {
public:
    CallbackDevice(std::unique_ptr<CallbackStream> stream, const DeviceDesc& desc, RenderFn render, void* user);
    ~CallbackDevice() override;
    bool open(std::string& error);
    bool start(std::string& error) override;
    void stop() noexcept override;
    DeviceInfo info() const override;
    bool suspended() const noexcept override;
    bool service(bool suspended, std::int64_t now, std::string& error);
    bool data(float* out, std::uint32_t frames, const StreamTime& time) noexcept;
    void disconnected() noexcept;

private:
    static void main(void* user);
    void close() noexcept;
    std::unique_ptr<CallbackStream> stream_;
    DeviceDesc desc_;
    RenderFn render_;
    void* user_;
    core::PreparedThread profiler_;
    mutable std::mutex info_mutex_;
    DeviceInfo info_;
    platform::ThreadHandle thread_{};
    std::atomic<bool> quit_{false}, lost_{false}, enabled_{false};
    std::atomic<std::uint32_t> period_{0};
    std::atomic<std::int64_t> latency_ns_{-1};
    std::uint64_t resumes_ = 0;
    std::int64_t retry_ns_ = 0;
    std::int32_t last_xruns_ = 0;
    bool opened_ = false, started_ = false;
};

}  // namespace jage::audio::detail
