#include <aaudio/AAudio.h>
#include <android/api-level.h>
#include <dlfcn.h>
#include <time.h>

#include <algorithm>

#include "device_callback.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {

struct AAudioApi {
    bool loaded = false;
    std::string unavailable;
    const char* (*convertResultToText)(aaudio_result_t) = nullptr;
    aaudio_result_t (*createStreamBuilder)(AAudioStreamBuilder**) = nullptr;
    void (*setDirection)(AAudioStreamBuilder*, aaudio_direction_t) = nullptr;
    void (*setFormat)(AAudioStreamBuilder*, aaudio_format_t) = nullptr;
    void (*setSampleRate)(AAudioStreamBuilder*, std::int32_t) = nullptr;
    void (*setChannelCount)(AAudioStreamBuilder*, std::int32_t) = nullptr;
    void (*setSharingMode)(AAudioStreamBuilder*, aaudio_sharing_mode_t) = nullptr;
    void (*setPerformanceMode)(AAudioStreamBuilder*, aaudio_performance_mode_t) = nullptr;
    void (*setUsage)(AAudioStreamBuilder*, aaudio_usage_t) = nullptr;
    void (*setDataCallback)(AAudioStreamBuilder*, AAudioStream_dataCallback, void*) = nullptr;
    void (*setErrorCallback)(AAudioStreamBuilder*, AAudioStream_errorCallback, void*) = nullptr;
    aaudio_result_t (*openStream)(AAudioStreamBuilder*, AAudioStream**) = nullptr;
    aaudio_result_t (*deleteBuilder)(AAudioStreamBuilder*) = nullptr;
    aaudio_format_t (*getFormat)(AAudioStream*) = nullptr;
    std::int32_t (*getFramesPerBurst)(AAudioStream*) = nullptr;
    std::int32_t (*getBufferCapacityInFrames)(AAudioStream*) = nullptr;
    aaudio_result_t (*setBufferSizeInFrames)(AAudioStream*, std::int32_t) = nullptr;
    std::int32_t (*getDeviceId)(AAudioStream*) = nullptr;
    std::int32_t (*getSampleRate)(AAudioStream*) = nullptr;
    std::int32_t (*getChannelCount)(AAudioStream*) = nullptr;
    std::int32_t (*getBufferSizeInFrames)(AAudioStream*) = nullptr;
    aaudio_result_t (*requestStart)(AAudioStream*) = nullptr;
    aaudio_result_t (*requestStop)(AAudioStream*) = nullptr;
    aaudio_stream_state_t (*getState)(AAudioStream*) = nullptr;
    aaudio_result_t (*waitForStateChange)(AAudioStream*, aaudio_stream_state_t, aaudio_stream_state_t*, std::int64_t) = nullptr;
    aaudio_result_t (*closeStream)(AAudioStream*) = nullptr;
    aaudio_result_t (*getTimestamp)(AAudioStream*, clockid_t, std::int64_t*, std::int64_t*) = nullptr;
    std::int64_t (*getFramesWritten)(AAudioStream*) = nullptr;
    std::int32_t (*getXRunCount)(AAudioStream*) = nullptr;
};

AAudioApi load_aaudio_api() {
    AAudioApi a;
    const int api_level = android_get_device_api_level();
    if (api_level < 26) {
        a.unavailable = "AAudio requires Android 8.0 (API 26)";
        return a;
    }
    void* lib = ::dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) {
        const char* why = ::dlerror();
        a.unavailable = std::string("libaaudio.so did not load") + (why != nullptr ? std::string(": ") + why : std::string());
        return a;
    }
    bool ok = true;
    const auto resolve = [&](auto& fn, const char* symbol) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(::dlsym(lib, symbol));
        if (fn == nullptr && ok) {
            ok = false;
            a.unavailable = std::string("libaaudio.so lacks ") + symbol;
        }
    };
    resolve(a.convertResultToText, "AAudio_convertResultToText");
    resolve(a.createStreamBuilder, "AAudio_createStreamBuilder");
    resolve(a.setDirection, "AAudioStreamBuilder_setDirection");
    resolve(a.setFormat, "AAudioStreamBuilder_setFormat");
    resolve(a.setSampleRate, "AAudioStreamBuilder_setSampleRate");
    resolve(a.setChannelCount, "AAudioStreamBuilder_setChannelCount");
    resolve(a.setSharingMode, "AAudioStreamBuilder_setSharingMode");
    resolve(a.setPerformanceMode, "AAudioStreamBuilder_setPerformanceMode");
    resolve(a.setDataCallback, "AAudioStreamBuilder_setDataCallback");
    resolve(a.setErrorCallback, "AAudioStreamBuilder_setErrorCallback");
    resolve(a.openStream, "AAudioStreamBuilder_openStream");
    resolve(a.deleteBuilder, "AAudioStreamBuilder_delete");
    resolve(a.getFormat, "AAudioStream_getFormat");
    resolve(a.getFramesPerBurst, "AAudioStream_getFramesPerBurst");
    resolve(a.getBufferCapacityInFrames, "AAudioStream_getBufferCapacityInFrames");
    resolve(a.setBufferSizeInFrames, "AAudioStream_setBufferSizeInFrames");
    resolve(a.getDeviceId, "AAudioStream_getDeviceId");
    resolve(a.getSampleRate, "AAudioStream_getSampleRate");
    resolve(a.getChannelCount, "AAudioStream_getChannelCount");
    resolve(a.getBufferSizeInFrames, "AAudioStream_getBufferSizeInFrames");
    resolve(a.requestStart, "AAudioStream_requestStart");
    resolve(a.requestStop, "AAudioStream_requestStop");
    resolve(a.getState, "AAudioStream_getState");
    resolve(a.waitForStateChange, "AAudioStream_waitForStateChange");
    resolve(a.closeStream, "AAudioStream_close");
    resolve(a.getTimestamp, "AAudioStream_getTimestamp");
    resolve(a.getFramesWritten, "AAudioStream_getFramesWritten");
    resolve(a.getXRunCount, "AAudioStream_getXRunCount");
    if (!ok) {
        ::dlclose(lib);
        return a;
    }
    if (api_level >= 28) a.setUsage = reinterpret_cast<decltype(a.setUsage)>(::dlsym(lib, "AAudioStreamBuilder_setUsage"));
    a.loaded = true;
    return a;
}

const AAudioApi& aaudio_api() {
    static const AAudioApi api = load_aaudio_api();
    return api;
}

bool result(const AAudioApi& api, aaudio_result_t code, std::string& error) {
    if (code >= 0) return true;
    error = api.convertResultToText(code);
    return false;
}

class AAudioOutput final : public detail::CallbackStream {
public:
    explicit AAudioOutput(const AAudioApi& api) : api_(api) {}

    bool open(const DeviceDesc& desc, detail::CallbackDevice& callback, DeviceInfo& info, std::string& error) override {
        AAudioStreamBuilder* builder = nullptr;
        if (!result(api_, api_.createStreamBuilder(&builder), error)) return false;
        api_.setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
        api_.setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
        api_.setSampleRate(builder, static_cast<std::int32_t>(desc.rate));
        api_.setChannelCount(builder, static_cast<std::int32_t>(desc.channels));
        api_.setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
        api_.setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        if (api_.setUsage != nullptr) api_.setUsage(builder, AAUDIO_USAGE_GAME);
        api_.setDataCallback(builder, &data, &callback);
        api_.setErrorCallback(builder, &failed, &callback);
        const aaudio_result_t opened = api_.openStream(builder, &stream_);
        (void)api_.deleteBuilder(builder);
        if (!result(api_, opened, error)) return false;
        if (api_.getFormat(stream_) != AAUDIO_FORMAT_PCM_FLOAT) { error = "AAudio did not provide float32 output"; return false; }
        const std::int32_t burst = api_.getFramesPerBurst(stream_);
        if (burst <= 0) { error = "AAudio reported no hardware burst"; return false; }
        const std::int32_t capacity = api_.getBufferCapacityInFrames(stream_);
        const std::int64_t desired = std::max<std::int64_t>(static_cast<std::int64_t>(burst) * 2, desc.period_frames);
        const auto buffer = static_cast<std::int32_t>(std::min<std::int64_t>(desired, capacity));
        if (!result(api_, api_.setBufferSizeInFrames(stream_, buffer), error)) return false;
        info.backend = "aaudio";
        info.name = "Android output " + std::to_string(api_.getDeviceId(stream_));
        info.rate = static_cast<std::uint32_t>(api_.getSampleRate(stream_));
        info.channels = static_cast<std::uint32_t>(api_.getChannelCount(stream_));
        info.frames_per_burst = static_cast<std::uint32_t>(burst);
        info.buffer_frames = static_cast<std::uint32_t>(api_.getBufferSizeInFrames(stream_));
        return true;
    }
    bool start(std::string& error) override { return result(api_, api_.requestStart(stream_), error); }
    void request_stop() noexcept override {
        if (stream_ == nullptr) return;
        const aaudio_result_t code = api_.requestStop(stream_);
        if (code < 0 && code != AAUDIO_ERROR_DISCONNECTED)
            core::emit(core::Severity::Warning, "audio", std::string("AAudio stop: ") + api_.convertResultToText(code));
    }
    void wait_stopped() noexcept override {
        if (stream_ == nullptr) return;
        aaudio_stream_state_t state = api_.getState(stream_);
        while (state == AAUDIO_STREAM_STATE_STOPPING) {
            const aaudio_result_t code = api_.waitForStateChange(stream_, state, &state, 1'000'000'000);
            if (code < 0) {
                if (code != AAUDIO_ERROR_DISCONNECTED)
                    core::emit(core::Severity::Warning, "audio", std::string("AAudio wait for stop: ") + api_.convertResultToText(code));
                break;
            }
        }
    }
    void close() noexcept override {
        if (stream_ == nullptr) return;
        (void)api_.closeStream(stream_);
        stream_ = nullptr;
    }

private:
    static aaudio_data_callback_result_t data(AAudioStream* stream, void* user, void* out, std::int32_t frames) {
        if (frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
        const AAudioApi& api = aaudio_api();
        detail::StreamTime time;
        time.timestamp_valid = api.getTimestamp(stream, CLOCK_MONOTONIC, &time.position, &time.presentation_ns) == AAUDIO_OK;
        time.written = api.getFramesWritten(stream);
        time.xruns = api.getXRunCount(stream);
        time.now_ns = platform::monotonic_ns();
        return static_cast<detail::CallbackDevice*>(user)->data(static_cast<float*>(out), static_cast<std::uint32_t>(frames), time)
            ? AAUDIO_CALLBACK_RESULT_CONTINUE : AAUDIO_CALLBACK_RESULT_STOP;
    }
    static void failed(AAudioStream*, void* user, aaudio_result_t) { static_cast<detail::CallbackDevice*>(user)->disconnected(); }
    const AAudioApi& api_;
    AAudioStream* stream_ = nullptr;
};

std::unique_ptr<Device> make_aaudio(const DeviceDesc& desc, RenderFn render, void* user, std::string& error) {
    const AAudioApi& api = aaudio_api();
    if (!api.loaded) { error = api.unavailable; return nullptr; }
    auto d = std::make_unique<detail::CallbackDevice>(std::make_unique<AAudioOutput>(api), desc, render, user);
    if (!d->open(error)) return nullptr;
    return d;
}

void register_aaudio_once() noexcept {
    static const bool done = [] {
        register_device_backend("aaudio", &make_aaudio, true);
        return true;
    }();
    (void)done;
}

struct Register { Register() { register_aaudio_once(); } };
const Register g_register;

}  // namespace
void link_aaudio() noexcept { register_aaudio_once(); }
}  // namespace jage::audio
