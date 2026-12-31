#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "device_callback.hpp"

namespace jage::audio::detail {

enum class OpenSlesFormat : std::uint8_t { Float32, Int16 };

// Platform interface under OpenSlesStream: implemented over libOpenSLES on Android and by a stand-in in host tests.
class OpenSlesBackend {
public:
    using BufferCallback = void (*)(void* user);
    virtual ~OpenSlesBackend() = default;
    [[nodiscard]] virtual bool open_player(std::uint32_t rate, std::uint32_t channels, std::uint32_t buffer_count, OpenSlesFormat format,
                                           BufferCallback on_buffer, void* user, std::string& error) = 0;
    [[nodiscard]] virtual bool set_playing(std::string& error) = 0;
    [[nodiscard]] virtual bool set_stopped(std::string& error) = 0;
    [[nodiscard]] virtual bool play_state_stopped() const noexcept = 0;
    [[nodiscard]] virtual bool clear_queue(std::string& error) = 0;
    [[nodiscard]] virtual bool enqueue(const void* data, std::uint32_t bytes) noexcept = 0;
    virtual void close_player() noexcept = 0;
};

// Converts interleaved float32 samples in [-1, 1] into signed 16-bit PCM with nearest rounding and NaN clamped to zero.
void convert_float_to_int16(const float* src, std::int16_t* dst, std::size_t count) noexcept;

// OpenSL ES buffer-queue output behind CallbackDevice: tries float32 PCM first, then int16 PCM, with a fixed double-buffered ring.
class OpenSlesStream final : public CallbackStream {
public:
    static constexpr std::uint32_t kBufferCount = 2;

    explicit OpenSlesStream(std::unique_ptr<OpenSlesBackend> backend);
    ~OpenSlesStream() override;

    bool open(const DeviceDesc& desc, CallbackDevice& callback, DeviceInfo& info, std::string& error) override;
    bool start(std::string& error) override;
    void request_stop() noexcept override;
    void wait_stopped() noexcept override;
    void close() noexcept override;

    [[nodiscard]] OpenSlesFormat format() const noexcept { return format_; }
    [[nodiscard]] std::uint32_t burst_frames() const noexcept { return burst_frames_; }
    // Invoked on the OpenSL ES buffer-queue thread when a queued buffer finishes playing.
    void on_buffer() noexcept;

private:
    static void buffer_trampoline(void* user);

    std::unique_ptr<OpenSlesBackend> backend_;
    CallbackDevice* callback_ = nullptr;
    OpenSlesFormat format_ = OpenSlesFormat::Float32;
    std::uint32_t rate_ = 48000;
    std::uint32_t burst_frames_ = 256;
    std::uint32_t channels_ = 2;
    std::uint32_t next_slot_ = 0;
    std::array<std::vector<float>, kBufferCount> float_slots_;
    std::array<std::vector<std::int16_t>, kBufferCount> int16_slots_;
    std::vector<float> scratch_;
    std::atomic<bool> stopping_{false};
    std::atomic<int> in_callback_{0};
};

}  // namespace jage::audio::detail
