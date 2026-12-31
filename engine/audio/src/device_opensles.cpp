#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <SLES/OpenSLES_AndroidConfiguration.h>

#include <memory>
#include <string>

#include "opensles_stream.hpp"

namespace jage::audio {

void link_aaudio() noexcept;

namespace {

bool sl_ok(SLresult code, const char* step, std::string& error) {
    if (code == SL_RESULT_SUCCESS) return true;
    error = std::string(step) + " failed (SLresult " + std::to_string(code) + ")";
    return false;
}

SLuint32 channel_mask_for(std::uint32_t channels, detail::OpenSlesFormat format) noexcept {
    if (channels == 1) return SL_SPEAKER_FRONT_CENTER;
    if (channels == 2) return SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT;
    return format == detail::OpenSlesFormat::Float32 ? SL_ANDROID_SPEAKER_USE_DEFAULT : 0u;
}

class AndroidOpenSlesBackend final : public detail::OpenSlesBackend {
public:
    ~AndroidOpenSlesBackend() override { close_player(); }

    bool open_player(std::uint32_t rate, std::uint32_t channels, std::uint32_t buffer_count, detail::OpenSlesFormat format,
                     BufferCallback on_buffer, void* user, std::string& error) override {
        close_player();
        if (format == detail::OpenSlesFormat::Int16 && channels > 2) {
            error = "OpenSL ES int16 fallback supports mono or stereo";
            return false;
        }
        on_buffer_ = on_buffer;
        user_ = user;
        if (!sl_ok(slCreateEngine(&engine_obj_, 0, nullptr, 0, nullptr, nullptr), "slCreateEngine", error)) { close_player(); return false; }
        if (!sl_ok((*engine_obj_)->Realize(engine_obj_, SL_BOOLEAN_FALSE), "engine Realize", error)) { close_player(); return false; }
        if (!sl_ok((*engine_obj_)->GetInterface(engine_obj_, SL_IID_ENGINE, &engine_), "SL_IID_ENGINE", error)) { close_player(); return false; }
        if (!sl_ok((*engine_)->CreateOutputMix(engine_, &mix_obj_, 0, nullptr, nullptr), "CreateOutputMix", error)) { close_player(); return false; }
        if (!sl_ok((*mix_obj_)->Realize(mix_obj_, SL_BOOLEAN_FALSE), "output mix Realize", error)) { close_player(); return false; }
        SLDataLocator_AndroidSimpleBufferQueue loc_queue{SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, buffer_count};
        SLAndroidDataFormat_PCM_EX pcm_ex{};
        SLDataFormat_PCM pcm16{};
        SLDataSource source{};
        source.pLocator = &loc_queue;
        if (format == detail::OpenSlesFormat::Float32) {
            pcm_ex.formatType = SL_ANDROID_DATAFORMAT_PCM_EX;
            pcm_ex.numChannels = channels;
            pcm_ex.sampleRate = rate * 1000u;
            pcm_ex.bitsPerSample = SL_PCMSAMPLEFORMAT_FIXED_32;
            pcm_ex.containerSize = 32;
            pcm_ex.channelMask = channel_mask_for(channels, format);
            pcm_ex.endianness = SL_BYTEORDER_LITTLEENDIAN;
            pcm_ex.representation = SL_ANDROID_PCM_REPRESENTATION_FLOAT;
            source.pFormat = &pcm_ex;
        } else {
            pcm16.formatType = SL_DATAFORMAT_PCM;
            pcm16.numChannels = channels;
            pcm16.samplesPerSec = rate * 1000u;
            pcm16.bitsPerSample = SL_PCMSAMPLEFORMAT_FIXED_16;
            pcm16.containerSize = SL_PCMSAMPLEFORMAT_FIXED_16;
            pcm16.channelMask = channel_mask_for(channels, format);
            pcm16.endianness = SL_BYTEORDER_LITTLEENDIAN;
            source.pFormat = &pcm16;
        }
        SLDataLocator_OutputMix loc_mix{SL_DATALOCATOR_OUTPUTMIX, mix_obj_};
        SLDataSink sink{&loc_mix, nullptr};
        const SLInterfaceID ids[2] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE, SL_IID_ANDROIDCONFIGURATION};
        const SLboolean req[2] = {SL_BOOLEAN_TRUE, SL_BOOLEAN_FALSE};
        if (!sl_ok((*engine_)->CreateAudioPlayer(engine_, &player_obj_, &source, &sink, 2, ids, req), "CreateAudioPlayer", error)) {
            close_player();
            return false;
        }
        SLAndroidConfigurationItf config = nullptr;
        if ((*player_obj_)->GetInterface(player_obj_, SL_IID_ANDROIDCONFIGURATION, &config) == SL_RESULT_SUCCESS && config != nullptr) {
            const SLint32 stream_type = SL_ANDROID_STREAM_MEDIA;
            (void)(*config)->SetConfiguration(config, SL_ANDROID_KEY_STREAM_TYPE, &stream_type, static_cast<SLuint32>(sizeof(stream_type)));
            const SLuint32 perf_mode = SL_ANDROID_PERFORMANCE_LATENCY;
            (void)(*config)->SetConfiguration(config, SL_ANDROID_KEY_PERFORMANCE_MODE, &perf_mode, static_cast<SLuint32>(sizeof(perf_mode)));
        }
        if (!sl_ok((*player_obj_)->Realize(player_obj_, SL_BOOLEAN_FALSE), "player Realize", error)) { close_player(); return false; }
        if (!sl_ok((*player_obj_)->GetInterface(player_obj_, SL_IID_PLAY, &play_), "SL_IID_PLAY", error)) { close_player(); return false; }
        if (!sl_ok((*player_obj_)->GetInterface(player_obj_, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &queue_), "SL_IID_ANDROIDSIMPLEBUFFERQUEUE", error)) {
            close_player();
            return false;
        }
        if (!sl_ok((*queue_)->RegisterCallback(queue_, &AndroidOpenSlesBackend::sl_callback, this), "RegisterCallback", error)) {
            close_player();
            return false;
        }
        return true;
    }

    bool set_playing(std::string& error) override {
        return play_ != nullptr && sl_ok((*play_)->SetPlayState(play_, SL_PLAYSTATE_PLAYING), "SetPlayState(PLAYING)", error);
    }

    bool set_stopped(std::string& error) override {
        if (play_ == nullptr) return true;
        return sl_ok((*play_)->SetPlayState(play_, SL_PLAYSTATE_STOPPED), "SetPlayState(STOPPED)", error);
    }

    bool play_state_stopped() const noexcept override {
        if (play_ == nullptr) return true;
        SLuint32 state = SL_PLAYSTATE_STOPPED;
        return (*play_)->GetPlayState(play_, &state) != SL_RESULT_SUCCESS || state == SL_PLAYSTATE_STOPPED;
    }

    bool clear_queue(std::string& error) override {
        if (queue_ == nullptr) return true;
        return sl_ok((*queue_)->Clear(queue_), "Clear", error);
    }

    bool enqueue(const void* data, std::uint32_t bytes) noexcept override {
        return queue_ != nullptr && (*queue_)->Enqueue(queue_, data, bytes) == SL_RESULT_SUCCESS;
    }

    void close_player() noexcept override {
        if (player_obj_ != nullptr) {
            (*player_obj_)->Destroy(player_obj_);
            player_obj_ = nullptr;
        }
        play_ = nullptr;
        queue_ = nullptr;
        if (mix_obj_ != nullptr) {
            (*mix_obj_)->Destroy(mix_obj_);
            mix_obj_ = nullptr;
        }
        if (engine_obj_ != nullptr) {
            (*engine_obj_)->Destroy(engine_obj_);
            engine_obj_ = nullptr;
        }
        engine_ = nullptr;
        on_buffer_ = nullptr;
        user_ = nullptr;
    }

private:
    static void sl_callback(SLAndroidSimpleBufferQueueItf, void* context) {
        auto* self = static_cast<AndroidOpenSlesBackend*>(context);
        if (self->on_buffer_ != nullptr) self->on_buffer_(self->user_);
    }

    SLObjectItf engine_obj_ = nullptr;
    SLEngineItf engine_ = nullptr;
    SLObjectItf mix_obj_ = nullptr;
    SLObjectItf player_obj_ = nullptr;
    SLPlayItf play_ = nullptr;
    SLAndroidSimpleBufferQueueItf queue_ = nullptr;
    BufferCallback on_buffer_ = nullptr;
    void* user_ = nullptr;
};

std::unique_ptr<Device> make_opensles(const DeviceDesc& desc, RenderFn render, void* user, std::string& error) {
    auto stream = std::make_unique<detail::OpenSlesStream>(std::make_unique<AndroidOpenSlesBackend>());
    auto device = std::make_unique<detail::CallbackDevice>(std::move(stream), desc, render, user);
    if (!device->open(error)) return nullptr;
    return device;
}

// Register aaudio first so auto-selection prefers AAudio on API 26+ and falls back to OpenSL ES below 26.
void register_opensles_once() noexcept {
    static const bool done = [] {
        link_aaudio();
        register_device_backend("opensles", &make_opensles, true);
        return true;
    }();
    (void)done;
}

struct Register { Register() { register_opensles_once(); } };
const Register g_register;

}  // namespace
void link_opensles() noexcept { register_opensles_once(); }
}  // namespace jage::audio
