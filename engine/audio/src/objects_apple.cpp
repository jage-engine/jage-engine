// Objects through Apple's spatial mixer unit, pulled inside the mixer's callback and added to its stereo output.
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "jage/audio/objects.hpp"

namespace jage::audio {
namespace {
constexpr float kDegrees = 57.29577951f;
constexpr std::uint32_t kTailFrames = 4096;  // silence an object's input gets before it is switched off

template <typename T>
bool device_property(AudioObjectID object, AudioObjectPropertySelector selector, AudioObjectPropertyScope scope, T& out) {
    const AudioObjectPropertyAddress a{selector, scope, kAudioObjectPropertyElementMain};
    UInt32 size = sizeof(T);
    return AudioObjectGetPropertyData(object, &a, 0, nullptr, &size, &out) == noErr;
}

// What the default output is: the unit renders headphones, the Mac's own speakers and other speakers each in its own way.
AUSpatialMixerOutputType output_type() {
    AudioDeviceID device = 0;
    if (!device_property(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, device) || device == 0) return kSpatialMixerOutputType_Headphones;
    UInt32 transport = 0, source = 0;
    (void)device_property(device, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, transport);
    (void)device_property(device, kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, source);
    if (transport == kAudioDeviceTransportTypeBuiltIn && source == 'ispk') return kSpatialMixerOutputType_BuiltInSpeakers;
    AudioStreamID streams[8] = {};
    UInt32 size = sizeof(streams), terminal = 0;
    const AudioObjectPropertyAddress sa{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(device, &sa, 0, nullptr, &size, streams) == noErr && size >= sizeof(AudioStreamID))
        (void)device_property(streams[0], kAudioStreamPropertyTerminalType, kAudioObjectPropertyScopeGlobal, terminal);
    const bool speakers = transport == kAudioDeviceTransportTypeHDMI || transport == kAudioDeviceTransportTypeDisplayPort || transport == kAudioDeviceTransportTypeAirPlay ||
                          terminal == kAudioStreamTerminalTypeSpeaker || terminal == kAudioStreamTerminalTypeHDMI || terminal == kAudioStreamTerminalTypeDisplayPort;
    return speakers ? kSpatialMixerOutputType_ExternalSpeakers : kSpatialMixerOutputType_Headphones;
}

class AppleObjects final : public ObjectRenderer {
public:
    ~AppleObjects() override {
        if (unit_ == nullptr) return;
        AudioUnitUninitialize(unit_);
        AudioComponentInstanceDispose(unit_);
    }

    bool open(const ObjectRendererDesc& desc, std::string& error) {
        if (desc.channels != 2) { error = "the spatial mixer unit renders a stereo output, and this one has " + std::to_string(desc.channels) + " channels"; return false; }
        type_ = desc.headphones ? kSpatialMixerOutputType_Headphones : output_type();
        const AudioComponentDescription cd{kAudioUnitType_Mixer, kAudioUnitSubType_SpatialMixer, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent component = AudioComponentFindNext(nullptr, &cd);
        if (component == nullptr || AudioComponentInstanceNew(component, &unit_) != noErr) { error = "the system has no spatial mixer unit"; return false; }
        const UInt32 inputs = kMaxObjects, slice = kMaxObjectFrames, type = type_;
        bool ok = set(kAudioUnitProperty_ElementCount, kAudioUnitScope_Input, 0, inputs) && set(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, slice);
        AudioStreamBasicDescription f{};
        f.mSampleRate = desc.rate;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = static_cast<AudioFormatFlags>(kAudioFormatFlagsNativeFloatPacked) | static_cast<AudioFormatFlags>(kAudioFormatFlagIsNonInterleaved);
        f.mBitsPerChannel = 32;
        f.mFramesPerPacket = 1;
        f.mBytesPerFrame = f.mBytesPerPacket = 4;
        f.mChannelsPerFrame = 2;
        ok = ok && set(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, f);
        AudioChannelLayout stereo{};
        stereo.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
        ok = ok && set(kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Output, 0, stereo) && set(kAudioUnitProperty_SpatialMixerOutputType, kAudioUnitScope_Global, 0, type);
        f.mChannelsPerFrame = 1;
        // the engine's own distance models and roll-off are in the samples already
        const UInt32 algorithm = kSpatializationAlgorithm_UseOutputType, mode = kSpatialMixerSourceMode_PointSource, flags = kSpatialMixerRenderingFlags_InterAuralDelay;
        for (UInt32 i = 0; i < inputs && ok; ++i) {
            input_[i] = Input{this, i};
            const AURenderCallbackStruct cb{&AppleObjects::input, &input_[i]};
            ok = set(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, i, f) && set(kAudioUnitProperty_SpatializationAlgorithm, kAudioUnitScope_Input, i, algorithm) &&
                 set(kAudioUnitProperty_SpatialMixerSourceMode, kAudioUnitScope_Input, i, mode) && set(kAudioUnitProperty_SpatialMixerRenderingFlags, kAudioUnitScope_Input, i, flags) &&
                 set(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, i, cb);
        }
        if (!ok || AudioUnitInitialize(unit_) != noErr) { error = "the spatial mixer unit refused its set-up"; return false; }
        for (UInt32 i = 0; i < inputs; ++i) (void)AudioUnitSetParameter(unit_, kSpatialMixerParam_Enable, kAudioUnitScope_Input, i, 0, 0);
        return true;
    }

    ObjectInfo info() const override {
        return {"apple", type_ == kSpatialMixerOutputType_Headphones ? "headphones" : type_ == kSpatialMixerOutputType_BuiltInSpeakers ? "built-in speakers" : "external speakers", kMaxObjects, false};
    }

    void render(const ObjectBlock& block, float* out, std::uint32_t channels) noexcept override {
        block_.fill(nullptr);
        for (std::uint32_t k = 0; k < block.count; ++k) {
            const UInt32 i = block.id[k];
            const Vec3 at = block.to[k];
            const float flat = std::sqrt(at.x * at.x + at.z * at.z);
            block_[i] = block.samples[k];
            parameter(kSpatialMixerParam_Azimuth, i, flat > 0 ? std::atan2(at.x, -at.z) * kDegrees : 0.0f);
            parameter(kSpatialMixerParam_Elevation, i, flat > 0 || at.y != 0 ? std::atan2(at.y, flat) * kDegrees : 0.0f);
            parameter(kSpatialMixerParam_Distance, i, std::sqrt(flat * flat + at.y * at.y));
            if (quiet_[i] >= kTailFrames) parameter(kSpatialMixerParam_Enable, i, 1);
            quiet_[i] = 0;
        }
        bool sounding = false;
        for (UInt32 i = 0; i < kMaxObjects; ++i) {
            if (quiet_[i] >= kTailFrames) continue;
            sounding = true;
            if (block_[i] != nullptr) continue;
            quiet_[i] += block.frames;
            if (quiet_[i] >= kTailFrames) parameter(kSpatialMixerParam_Enable, i, 0);
        }
        if (!sounding || channels < 2) return;
        Buffers io{2, {{1, static_cast<UInt32>(block.frames * 4), left_.data()}, {1, static_cast<UInt32>(block.frames * 4), right_.data()}}};
        AudioTimeStamp time{};
        time.mSampleTime = static_cast<Float64>(frame_);
        time.mFlags = kAudioTimeStampSampleTimeValid;
        frame_ += block.frames;
        AudioUnitRenderActionFlags flags = 0;
        if (AudioUnitRender(unit_, &flags, &time, 0, block.frames, reinterpret_cast<AudioBufferList*>(&io)) != noErr) return;
        const auto* const l = static_cast<const float*>(io.buffers[0].mData);
        const auto* const r = static_cast<const float*>(io.buffers[1].mData);
        for (std::uint32_t f = 0; f < block.frames; ++f) { out[f * channels] += l[f]; out[f * channels + 1] += r[f]; }
    }

private:
    struct Input { AppleObjects* self = nullptr; UInt32 index = 0; };
    struct Buffers { UInt32 count; AudioBuffer buffers[2]; };  // an AudioBufferList of two
    static_assert(offsetof(Buffers, buffers) == offsetof(AudioBufferList, mBuffers));

    template <typename T>
    bool set(AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement element, const T& value) { return AudioUnitSetProperty(unit_, id, scope, element, &value, sizeof(T)) == noErr; }
    void parameter(AudioUnitParameterID id, UInt32 element, float value) noexcept { (void)AudioUnitSetParameter(unit_, id, kAudioUnitScope_Input, element, value, 0); }

    static OSStatus input(void* user, AudioUnitRenderActionFlags* flags, const AudioTimeStamp*, UInt32, UInt32 frames, AudioBufferList* io) {
        const Input& in = *static_cast<const Input*>(user);
        const float* const samples = in.self->block_[in.index];
        if (io == nullptr || io->mNumberBuffers == 0 || io->mBuffers[0].mData == nullptr) return noErr;
        if (samples != nullptr) { std::memcpy(io->mBuffers[0].mData, samples, frames * sizeof(float)); return noErr; }
        std::memset(io->mBuffers[0].mData, 0, frames * sizeof(float));
        if (flags != nullptr) *flags |= kAudioUnitRenderAction_OutputIsSilence;
        return noErr;
    }

    AudioComponentInstance unit_ = nullptr;
    UInt32 type_ = kSpatialMixerOutputType_Headphones;
    std::array<Input, kMaxObjects> input_{};
    std::array<const float*, kMaxObjects> block_{};
    std::array<std::uint32_t, kMaxObjects> quiet_ = [] { std::array<std::uint32_t, kMaxObjects> q{}; q.fill(kTailFrames); return q; }();
    std::array<float, kMaxObjectFrames> left_{}, right_{};
    std::uint64_t frame_ = 0;
};

std::unique_ptr<ObjectRenderer> make_apple(const ObjectRendererDesc& desc, std::string& error) {
    auto made = std::make_unique<AppleObjects>();
    if (!made->open(desc, error)) return nullptr;
    return made;
}

JAGE_OBJECT_RENDERER("apple", &make_apple, true);
}  // namespace

void link_apple_objects() noexcept {}

}  // namespace jage::audio
