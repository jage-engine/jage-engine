#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "device_callback.hpp"
#include "opensles_stream.hpp"
#include "jage/audio/audio.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace a = jage::audio;
namespace {
enum class StreamCall { Open, Start, Continue, Stop, RequestStop, WaitStopped, Close };
class StandIn final : public a::detail::CallbackStream {
public:
    bool open(const a::DeviceDesc& desc, a::detail::CallbackDevice& callback, a::DeviceInfo& info, std::string& error) override {
        record(StreamCall::Open);
        ++opens;
        target = &callback;
        requested = desc;
        if (fail_open) { error = "route unavailable"; return false; }
        info.backend = "stand-in";
        info.rate = bad_format ? 44100 : desc.rate;
        info.channels = desc.channels;
        info.frames_per_burst = opens == 1 ? 192 : 240;
        info.buffer_frames = info.frames_per_burst * 2;
        return true;
    }
    bool start(std::string& error) override { record(StreamCall::Start); ++starts; if (fail_start) error = "start refused"; return !fail_start; }
    void request_stop() noexcept override {
        record(StreamCall::RequestStop);
        if (calls != nullptr) {
            std::array<float, 2> out{1, 1};
            JAGE_CHECK(pump(out.data(), 1));
            JAGE_CHECK(out[0] == 0 && out[1] == 0);
        }
    }
    void wait_stopped() noexcept override { record(StreamCall::WaitStopped); }
    void close() noexcept override { record(StreamCall::Close); ++closes; }
    bool pump(float* out, std::uint32_t frames) {
        const bool keep_running = target->data(out, frames, {});
        record(keep_running ? StreamCall::Continue : StreamCall::Stop);
        return keep_running;
    }
    void record(StreamCall call) { if (calls != nullptr) calls->push_back(call); }
    std::vector<StreamCall>* calls = nullptr;
    a::DeviceDesc requested;
    a::detail::CallbackDevice* target = nullptr;
    int opens = 0, starts = 0, closes = 0;
    bool fail_open = false, fail_start = false, bad_format = false;
};
struct Pull {
    std::uint32_t frames = 0, calls = 0;
    std::int64_t time = 0;
    static void render(void* user, float* out, std::uint32_t count, std::uint32_t channels, std::int64_t ns) {
        auto& p = *static_cast<Pull*>(user);
        for (std::uint32_t f = 0; f < count; ++f)
            for (std::uint32_t c = 0; c < channels; ++c) out[static_cast<std::size_t>(f) * channels + c] = static_cast<float>(p.frames + f);
        p.frames += count;
        ++p.calls;
        p.time = ns;
        jage::core::record_zone("stand-in mix", "audio", 1, 2);
    }
};
}

JAGE_TEST(aaudio, suspend_resume_and_shutdown_stop_outside_the_callback_before_close) {
    using enum StreamCall;
    std::vector<StreamCall> calls;
    Pull pull;
    {
        auto stream = std::make_unique<StandIn>();
        StandIn& native = *stream;
        native.calls = &calls;
        a::detail::CallbackDevice device(std::move(stream), a::DeviceDesc{}, &Pull::render, &pull);
        std::string error;
        std::array<float, 2> out{1, 1};
        JAGE_CHECK(device.open(error) && device.service(false, 0, error));
        JAGE_CHECK(native.pump(out.data(), 1) && pull.calls == 1);
        jage::platform::backend::set_application_suspended(true);
        const bool continued = native.pump(out.data(), 1);
        JAGE_CHECK(out[0] == 0 && out[1] == 0 && pull.calls == 1);
        JAGE_CHECK(device.service(true, 1, error) && device.service(true, 2, error));
        jage::platform::backend::set_application_suspended(false);
        JAGE_CHECK(continued);
        JAGE_CHECK((calls == std::vector<StreamCall>{Open, Start, Continue, Continue, RequestStop, Continue, WaitStopped, Close}));
        calls.clear();
        JAGE_CHECK(device.service(false, 3, error) && native.pump(out.data(), 1));
        JAGE_CHECK(pull.calls == 2);
        jage::platform::backend::set_application_suspended(true);
        jage::platform::backend::set_application_suspended(false);
        JAGE_CHECK(device.service(false, 4, error));
        JAGE_CHECK((calls == std::vector<StreamCall>{Open, Start, Continue, RequestStop, Continue, WaitStopped, Close, Open, Start}));
        calls.clear();
        device.stop();
        device.stop();
    }
    JAGE_CHECK((calls == std::vector<StreamCall>{RequestStop, Continue, WaitStopped, Close}));
    JAGE_CHECK(pull.calls == 2);
}

JAGE_TEST(aaudio, partial_bursts_underrun_disconnect_reopen_and_activity_pause) {
    auto stream = std::make_unique<StandIn>();
    StandIn& native = *stream;
    Pull pull;
    a::detail::CallbackDevice device(std::move(stream), a::DeviceDesc{}, &Pull::render, &pull);
    std::string error;
    JAGE_CHECK(device.open(error));
    JAGE_CHECK(device.service(false, 0, error));
    JAGE_CHECK(native.opens == 1 && native.starts == 1 && device.alive());
    std::array<float, 386> out;
    out.fill(-1);
    a::detail::StreamTime time{1'000'000'000, 1480, 1000, 995'000'000, 0, true};
    const std::size_t bytes = jage::core::profiler_ring_bytes();
    JAGE_CHECK(device.data(out.data() + 1, 37, time));
    JAGE_CHECK(out[0] == -1 && out[75] == -1 && out[73] == 36 && out[74] == 36);
    JAGE_CHECK(pull.frames == 37 && pull.time == 1'005'000'000);
    JAGE_CHECK(device.info().measured_output_latency == 0.005);
    time.xruns = 1;
    JAGE_CHECK(device.data(out.data() + 1, 155, time));
    JAGE_CHECK(pull.frames == 192 && out[1] == 37 && out[310] == 191 && out[311] == -1);
    JAGE_CHECK(device.data(out.data() + 1, 192, time));
    JAGE_CHECK(device.xruns() == 1 && pull.frames == 384);
    JAGE_CHECK(jage::core::profiler_ring_bytes() == bytes);
    native.target->disconnected();
    JAGE_CHECK(!device.alive());
    JAGE_CHECK(device.data(out.data() + 1, 192, time));
    JAGE_CHECK(out[1] == 0 && out[384] == 0 && out[385] == -1 && pull.frames == 384);
    native.fail_open = true;
    JAGE_CHECK(!device.service(false, 10, error));
    JAGE_CHECK(!device.alive() && device.info().measured_output_latency < 0);
    const int opens = native.opens;
    JAGE_CHECK(device.service(false, 100, error) && native.opens == opens);
    native.fail_open = false;
    JAGE_CHECK(device.service(false, 500'000'010, error));
    JAGE_CHECK(device.alive() && native.starts == 2 && native.requested.rate == 48000 && native.requested.channels == 2);
    JAGE_CHECK(device.info().frames_per_burst == 240);
    time.xruns = 0;
    time.timestamp_valid = false;
    JAGE_CHECK(device.data(out.data() + 1, 48, time));
    JAGE_CHECK(pull.frames == 432 && pull.time == 0 && device.xruns() == 1);
    time.xruns = 2;
    JAGE_CHECK(device.data(out.data() + 1, 48, time));
    JAGE_CHECK(device.xruns() == 3);
    jage::platform::backend::set_application_suspended(true);
    JAGE_CHECK(device.suspended() && device.data(out.data() + 1, 48, time));
    JAGE_CHECK(device.service(true, 600'000'000, error));
    JAGE_CHECK(!device.alive());
    const int paused_opens = native.opens;
    JAGE_CHECK(device.service(true, 900'000'000, error) && native.opens == paused_opens);
    jage::platform::backend::set_application_suspended(false);
    JAGE_CHECK(device.service(false, 1'000'000'000, error));
    JAGE_CHECK(device.alive() && native.starts == 3);
    jage::platform::backend::set_application_suspended(true);
    JAGE_CHECK(device.data(out.data() + 1, 48, time));
    jage::platform::backend::set_application_suspended(false);
    JAGE_CHECK(device.service(false, 1'001'000'000, error));
    JAGE_CHECK(device.alive() && native.starts == 4);
    device.stop();
    JAGE_CHECK(!device.alive());
}

JAGE_TEST(aaudio, rejects_changed_format_and_recovers_from_start_failure) {
    auto stream = std::make_unique<StandIn>();
    StandIn& native = *stream;
    Pull pull;
    a::detail::CallbackDevice device(std::move(stream), a::DeviceDesc{}, &Pull::render, &pull);
    std::string error;
    native.bad_format = true;
    JAGE_CHECK(!device.open(error) && native.closes == 1);
    native.bad_format = false;
    native.fail_start = true;
    JAGE_CHECK(!device.service(false, 0, error) && !device.alive());
    native.fail_start = false;
    JAGE_CHECK(device.service(false, 500'000'000, error) && device.alive());
}

JAGE_TEST(aaudio, an_engine_started_during_activity_pause_keeps_its_native_device) {
    a::register_device_backend("paused-stream", [](const a::DeviceDesc& desc, a::RenderFn render, void* user, std::string& error) -> std::unique_ptr<a::Device> {
        auto device = std::make_unique<a::detail::CallbackDevice>(std::make_unique<StandIn>(), desc, render, user);
        if (!device->open(error)) return nullptr;
        return device;
    }, false);
    jage::platform::backend::set_application_suspended(true);
    a::Engine& engine = a::engine();
    a::EngineDesc desc;
    desc.device = "paused-stream";
    std::string error;
    JAGE_CHECK(engine.start(desc, error));
    JAGE_CHECK(engine.running() && engine.device_info().backend == "stand-in");
    JAGE_CHECK(engine.stats().callbacks == 0 && !engine.stats().device_alive);
    engine.stop();
    jage::platform::backend::set_application_suspended(false);
}

namespace {

enum class SlCall { OpenFloat, OpenInt16, Enqueue, SetPlaying, SetStopped, ClearQueue, Close };

class StandInOpenSles final : public a::detail::OpenSlesBackend {
public:
    bool open_player(std::uint32_t rate, std::uint32_t channels, std::uint32_t buffer_count, a::detail::OpenSlesFormat format,
                     BufferCallback on_buffer, void* user, std::string& error) override {
        calls.push_back(format == a::detail::OpenSlesFormat::Float32 ? SlCall::OpenFloat : SlCall::OpenInt16);
        last_rate = rate;
        last_channels = channels;
        last_buffers = buffer_count;
        if (format == a::detail::OpenSlesFormat::Float32 && reject_float) { error = "float32 unsupported"; return false; }
        if (format == a::detail::OpenSlesFormat::Int16 && reject_int16) { error = "int16 unsupported"; return false; }
        callback = on_buffer;
        user_data = user;
        stopped = true;
        return true;
    }
    bool set_playing(std::string& error) override {
        calls.push_back(SlCall::SetPlaying);
        if (fail_play) { error = "play refused"; return false; }
        stopped = false;
        return true;
    }
    bool set_stopped(std::string&) override {
        calls.push_back(SlCall::SetStopped);
        if (fire_callback_on_stop && callback != nullptr) callback(user_data);
        stopped = true;
        return true;
    }
    bool play_state_stopped() const noexcept override { return stopped; }
    bool clear_queue(std::string&) override {
        calls.push_back(SlCall::ClearQueue);
        return true;
    }
    bool enqueue(const void* data, std::uint32_t bytes) noexcept override {
        calls.push_back(SlCall::Enqueue);
        if (fail_enqueue) return false;
        const auto* raw = static_cast<const std::uint8_t*>(data);
        enqueued.emplace_back(raw, raw + bytes);
        enqueued_ptrs.push_back(data);
        return true;
    }
    void close_player() noexcept override {
        calls.push_back(SlCall::Close);
        callback = nullptr;
        user_data = nullptr;
        stopped = true;
    }
    void fire() { if (callback != nullptr) callback(user_data); }

    std::vector<SlCall> calls;
    std::vector<std::vector<std::uint8_t>> enqueued;
    std::vector<const void*> enqueued_ptrs;
    BufferCallback callback = nullptr;
    void* user_data = nullptr;
    std::uint32_t last_rate = 0, last_channels = 0, last_buffers = 0;
    bool stopped = true;
    bool reject_float = false, reject_int16 = false, fail_play = false, fail_enqueue = false, fire_callback_on_stop = false;
};

struct PatternPull {
    std::uint32_t calls = 0;
    std::int64_t last_output_ns = 0;
    std::vector<float> pattern;
    static void render(void* user, float* out, std::uint32_t frames, std::uint32_t channels, std::int64_t output_ns) {
        auto& p = *static_cast<PatternPull*>(user);
        p.last_output_ns = output_ns;
        const std::size_t n = static_cast<std::size_t>(frames) * channels;
        for (std::size_t i = 0; i < n; ++i)
            out[i] = p.pattern.empty() ? static_cast<float>(p.calls + 1) * 0.25f : p.pattern[i % p.pattern.size()];
        ++p.calls;
    }
};

}  // namespace

JAGE_TEST(opensles, float32_buffer_queue_primes_silence_renders_ring_and_stops_cleanly) {
    using enum SlCall;
    auto backend = std::make_unique<StandInOpenSles>();
    StandInOpenSles& sl = *backend;
    sl.fire_callback_on_stop = true;
    auto stream = std::make_unique<a::detail::OpenSlesStream>(std::move(backend));
    a::detail::OpenSlesStream& s = *stream;
    PatternPull pull;
    a::DeviceDesc desc;
    desc.rate = 48000;
    desc.channels = 2;
    desc.period_frames = 256;
    a::detail::CallbackDevice device(std::move(stream), desc, &PatternPull::render, &pull);
    std::string error;
    JAGE_CHECK(device.open(error));
    JAGE_CHECK(s.format() == a::detail::OpenSlesFormat::Float32 && s.burst_frames() == 256);
    const a::DeviceInfo info = device.info();
    JAGE_CHECK(info.backend == "opensles" && info.rate == 48000 && info.channels == 2 && info.frames_per_burst == 256 && info.buffer_frames == 512);
    JAGE_CHECK(sl.last_rate == 48000 && sl.last_channels == 2 && sl.last_buffers == a::detail::OpenSlesStream::kBufferCount);
    JAGE_CHECK(device.service(false, 0, error) && device.alive());
    // Start clears any stale queue and primes both slots with silence before SetPlayState(PLAYING).
    JAGE_CHECK((sl.calls == std::vector<SlCall>{OpenFloat, ClearQueue, Enqueue, Enqueue, SetPlaying}));
    JAGE_CHECK(sl.enqueued.size() == 2 && sl.enqueued[0].size() == 256u * 2u * sizeof(float));
    JAGE_CHECK(sl.enqueued_ptrs[0] != sl.enqueued_ptrs[1]);
    for (std::uint8_t byte : sl.enqueued[0]) JAGE_CHECK(byte == 0);
    // Two callbacks alternate across the two ring slots, report queued speaker time, and keep measured latency negative.
    const std::int64_t before_fire = jage::platform::monotonic_ns();
    const std::int64_t queued_ns = static_cast<std::int64_t>(256) * 1'000'000'000LL / 48000;
    sl.fire();
    JAGE_CHECK(pull.last_output_ns >= before_fire + queued_ns && device.info().measured_output_latency < 0.0);
    sl.fire();
    JAGE_CHECK(pull.calls == 2 && sl.enqueued.size() == 4);
    JAGE_CHECK(sl.enqueued_ptrs[2] == sl.enqueued_ptrs[0] && sl.enqueued_ptrs[3] == sl.enqueued_ptrs[1]);
    float first_sample = 0.0f, second_sample = 0.0f;
    std::memcpy(&first_sample, sl.enqueued[2].data(), sizeof(float));
    std::memcpy(&second_sample, sl.enqueued[3].data(), sizeof(float));
    JAGE_CHECK(first_sample == 0.25f && second_sample == 0.5f);
    // Suspend silences in-flight callback, then stops outside the callback and ignores a late callback during stop.
    jage::platform::backend::set_application_suspended(true);
    sl.fire();
    JAGE_CHECK(pull.calls == 2 && sl.enqueued.size() == 5);
    float silent = 1.0f;
    std::memcpy(&silent, sl.enqueued[4].data(), sizeof(float));
    JAGE_CHECK(silent == 0.0f);
    const std::size_t before_stop = sl.enqueued.size();
    sl.calls.clear();
    JAGE_CHECK(device.service(true, 10, error) && !device.alive());
    JAGE_CHECK(sl.enqueued.size() == before_stop);
    JAGE_CHECK((sl.calls == std::vector<SlCall>{SetStopped, ClearQueue, ClearQueue, Close}));
    // Resume reopens and restarts cleanly, and repeated stop is safe.
    jage::platform::backend::set_application_suspended(false);
    sl.calls.clear();
    JAGE_CHECK(device.service(false, 20, error) && device.alive());
    JAGE_CHECK((sl.calls == std::vector<SlCall>{OpenFloat, ClearQueue, Enqueue, Enqueue, SetPlaying}));
    device.stop();
    device.stop();
    JAGE_CHECK(!device.alive());
}

JAGE_TEST(opensles, int16_fallback_clamps_samples_and_recovers_from_enqueue_failure) {
    using enum SlCall;
    const std::array<float, 8> probe = {-1.5f, -1.0f, -0.5f, 0.0f, 0.5f, 1.0f, 2.0f, std::numeric_limits<float>::quiet_NaN()};
    std::array<std::int16_t, 8> converted{};
    a::detail::convert_float_to_int16(probe.data(), converted.data(), probe.size());
    JAGE_CHECK(converted[0] == -32767 && converted[1] == -32767 && converted[2] == -16384 && converted[3] == 0);
    JAGE_CHECK(converted[4] == 16384 && converted[5] == 32767 && converted[6] == 32767 && converted[7] == 0);

    auto backend = std::make_unique<StandInOpenSles>();
    StandInOpenSles& sl = *backend;
    sl.reject_float = true;
    auto stream = std::make_unique<a::detail::OpenSlesStream>(std::move(backend));
    a::detail::OpenSlesStream& s = *stream;
    PatternPull pull;
    pull.pattern = {-1.5f, 0.5f, 1.5f, std::numeric_limits<float>::infinity()};
    a::DeviceDesc desc;
    desc.rate = 44100;
    desc.channels = 2;
    desc.period_frames = 128;
    a::detail::CallbackDevice device(std::move(stream), desc, &PatternPull::render, &pull);
    std::string error;
    JAGE_CHECK(device.open(error));
    JAGE_CHECK(s.format() == a::detail::OpenSlesFormat::Int16 && device.info().backend == "opensles");
    JAGE_CHECK((sl.calls == std::vector<SlCall>{OpenFloat, OpenInt16}));
    JAGE_CHECK(device.service(false, 0, error) && device.alive());
    sl.fire();
    JAGE_CHECK(sl.enqueued.size() == 3 && sl.enqueued[2].size() == 128u * 2u * sizeof(std::int16_t));
    std::array<std::int16_t, 4> pcm{};
    std::memcpy(pcm.data(), sl.enqueued[2].data(), sizeof(pcm));
    JAGE_CHECK(pcm[0] == -32767 && pcm[1] == 16384 && pcm[2] == 32767 && pcm[3] == 0);
    // An Enqueue failure marks the device lost, and service() reopens it cleanly once the backend recovers.
    sl.fail_enqueue = true;
    sl.fire();
    JAGE_CHECK(!device.alive());
    sl.fail_enqueue = false;
    JAGE_CHECK(device.service(false, 100, error) && device.alive());
    device.stop();
}

JAGE_TEST(opensles, refuses_when_both_formats_fail_and_cleans_up_on_start_failure) {
    auto backend = std::make_unique<StandInOpenSles>();
    StandInOpenSles& sl = *backend;
    sl.reject_float = true;
    sl.reject_int16 = true;
    PatternPull pull;
    a::detail::CallbackDevice device(std::make_unique<a::detail::OpenSlesStream>(std::move(backend)), a::DeviceDesc{}, &PatternPull::render, &pull);
    std::string error;
    JAGE_CHECK(!device.open(error) && error.find("float32 unsupported") != std::string::npos && error.find("int16 unsupported") != std::string::npos);

    auto start_backend = std::make_unique<StandInOpenSles>();
    StandInOpenSles& sl2 = *start_backend;
    sl2.fail_play = true;
    a::detail::CallbackDevice start_device(std::make_unique<a::detail::OpenSlesStream>(std::move(start_backend)), a::DeviceDesc{}, &PatternPull::render, &pull);
    JAGE_CHECK(start_device.open(error));
    JAGE_CHECK(!start_device.service(false, 0, error) && !start_device.alive() && error == "play refused");
    sl2.fail_play = false;
    JAGE_CHECK(start_device.service(false, 500'000'000, error) && start_device.alive());
    start_device.stop();
}
