#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// Native audio output (manual chapter 30, "Devices"): CoreAudio, WASAPI, PulseAudio, ALSA, AAudio, OpenSL ES, a real-time null device and an offline device the host pulls.
namespace jage::audio {

class ObjectRenderer;

struct DeviceInfo {
    std::string backend;               // "coreaudio", "wasapi", "pulse", "alsa", "aaudio", "opensles", "null", "offline" or a console backend's name
    std::string name;                  // the endpoint's name
    std::uint32_t rate = 48000;        // frames per second the device runs at
    std::uint32_t channels = 2;        // interleaved output channels
    std::uint32_t speakers = 0;        // the WAVE channel mask of their speakers; 0: the standard one of the count (layout.hpp)
    std::uint32_t period_frames = 0;   // frames per callback (the largest the device asks for)
    std::uint32_t buffer_frames = 0;   // frames the device queues ahead of the speaker
    double device_latency = 0;         // seconds the endpoint adds after the buffer (converters, safety offset)
    std::uint32_t frames_per_burst = 0; // hardware burst, distinct from a variable callback length
    double measured_output_latency = -1; // seconds from a hardware timestamp; negative until measured
    [[nodiscard]] double output_latency() const noexcept { return measured_output_latency >= 0 ? measured_output_latency : rate == 0 ? 0 : static_cast<double>(buffer_frames) / rate + device_latency; }
};

// Fills `frames` interleaved frames; `output_ns` is the monotonic time the first frame reaches the speaker, 0 when the backend cannot tell.
using RenderFn = void (*)(void* user, float* out, std::uint32_t frames, std::uint32_t channels, std::int64_t output_ns);

struct DeviceDesc {
    std::string backend;               // empty: the platform's native backend, falling back to "null"
    std::uint32_t rate = 48000;        // 0: the endpoint's own rate
    std::uint32_t channels = 0;        // what the mixer makes, for a backend that cannot ask its endpoint; 0: the endpoint's own, else stereo
    std::uint32_t period_frames = 256; // the period asked for; the backend rounds to what the endpoint allows
    bool objects = false;              // an endpoint that takes sounds with a place of their own is opened for them
    bool again = false;                // the last try was refused: what an open has to say was said then
    bool look = false;                 // for an output beside one that runs: an empty name falls back to nothing
};

// Denormals flushed to zero while it lives (FTZ and DAZ); every device thread and the offline pull hold one.
class FlushDenormals {
public:
    FlushDenormals() noexcept;
    ~FlushDenormals();
    FlushDenormals(const FlushDenormals&) = delete;
    FlushDenormals& operator=(const FlushDenormals&) = delete;
private:
    [[maybe_unused]] std::uint64_t saved_ = 0;  // unused on wasm32, whose arithmetic has no flush mode
};

class Device {
public:
    virtual ~Device() = default;
    [[nodiscard]] virtual bool start(std::string& error) = 0;
    virtual void stop() noexcept = 0;
    // A copy: a backend that follows the default endpoint refreshes it from another thread.
    [[nodiscard]] virtual DeviceInfo info() const = 0;
    // False while the endpoint is gone and the backend waits for another (nothing renders then).
    [[nodiscard]] bool alive() const noexcept { return alive_.load(std::memory_order_acquire); }
    [[nodiscard]] virtual bool suspended() const noexcept { return false; }
    // Times the endpoint ran dry (ALSA's EPIPE, an empty WASAPI buffer).
    [[nodiscard]] std::uint64_t xruns() const noexcept { return xruns_.load(std::memory_order_relaxed); }
    // The offline device renders when pulled; real devices call the render function from their own real-time thread.
    [[nodiscard]] virtual bool pulled() const noexcept { return false; }
    virtual void pull(std::uint32_t frames) noexcept { (void)frames; }
    // The endpoint's layout is no longer the one info() named: the output goes on, converted, and the director opens it again.
    [[nodiscard]] bool changed() const noexcept { return changed_.load(std::memory_order_acquire); }
    // The object renderer of an endpoint opened for objects (DeviceDesc::objects); null: it has none.
    [[nodiscard]] virtual ObjectRenderer* objects() noexcept { return nullptr; }

protected:
    std::atomic<bool> alive_{true};
    std::atomic<bool> changed_{false};
    std::atomic<std::uint64_t> xruns_{0};
};

using DeviceFactory = std::unique_ptr<Device> (*)(const DeviceDesc& desc, RenderFn render, void* user, std::string& error);
// A console platform adds its backend at static initialisation; the first registered native backend is the default. Returns the factory a name had.
DeviceFactory register_device_backend(std::string_view name, DeviceFactory factory, bool native) noexcept;
[[nodiscard]] std::vector<std::string> device_backends();
[[nodiscard]] std::unique_ptr<Device> open_device(const DeviceDesc& desc, RenderFn render, void* user, std::string& error);

}  // namespace jage::audio
