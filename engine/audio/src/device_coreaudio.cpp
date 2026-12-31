// CoreAudio output through the default-output AudioUnit, which follows the system's default device; each device gets the asked period.
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "jage/audio/device.hpp"
#include "jage/audio/layout.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {

template <typename T>
bool get_property(AudioObjectID object, AudioObjectPropertySelector selector, AudioObjectPropertyScope scope, T& out) {
    const AudioObjectPropertyAddress a{selector, scope, kAudioObjectPropertyElementMain};
    UInt32 size = sizeof(T);
    return AudioObjectGetPropertyData(object, &a, 0, nullptr, &size, &out) == noErr;
}

class CoreAudioDevice;
// The devices the HAL may still notify: its listener thread finds a device here under the lock, or not at all; immortal.
std::mutex& listeners_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
std::set<const CoreAudioDevice*>& listeners() {
    static auto* s = new std::set<const CoreAudioDevice*>();
    return *s;
}

constexpr AudioObjectPropertyAddress kPreferredLayout{kAudioDevicePropertyPreferredChannelLayout, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};

// The labels of a mask's channels in WAVE order; a pair of surrounds alone is Core Audio's left and right surround.
AudioChannelLabel label_of(std::uint32_t mask, std::uint32_t bit) noexcept {
    const bool both = (mask & speaker_bit(Speaker::BackLeft)) != 0 && (mask & speaker_bit(Speaker::SideLeft)) != 0;
    switch (static_cast<Speaker>(bit)) {
        case Speaker::FrontLeft: return kAudioChannelLabel_Left;
        case Speaker::FrontRight: return kAudioChannelLabel_Right;
        case Speaker::FrontCenter: return kAudioChannelLabel_Center;
        case Speaker::LowFrequency: return kAudioChannelLabel_LFEScreen;
        case Speaker::BackLeft: return both ? kAudioChannelLabel_RearSurroundLeft : kAudioChannelLabel_LeftSurround;
        case Speaker::BackRight: return both ? kAudioChannelLabel_RearSurroundRight : kAudioChannelLabel_RightSurround;
        case Speaker::SideLeft: return kAudioChannelLabel_LeftSurround;
        case Speaker::SideRight: return kAudioChannelLabel_RightSurround;
        default: return kAudioChannelLabel_Unknown;
    }
}

// A layout property's bytes: a header with `n` channel descriptions behind it.
std::vector<std::uint8_t> channel_layout(std::uint32_t mask) {
    std::vector<AudioChannelDescription> channels;
    for (std::uint32_t bit = 0; bit < kSpeakers; ++bit)
        if ((mask & (std::uint32_t{1} << bit)) != 0) { AudioChannelDescription d{}; d.mChannelLabel = label_of(mask, bit); channels.push_back(d); }
    std::vector<std::uint8_t> bytes(offsetof(AudioChannelLayout, mChannelDescriptions) + channels.size() * sizeof(AudioChannelDescription));
    AudioChannelLayout head{};
    head.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
    head.mNumberChannelDescriptions = static_cast<UInt32>(channels.size());
    std::memcpy(bytes.data(), &head, offsetof(AudioChannelLayout, mChannelDescriptions));
    std::memcpy(bytes.data() + offsetof(AudioChannelLayout, mChannelDescriptions), channels.data(), channels.size() * sizeof(AudioChannelDescription));
    return bytes;
}

// 8 or 6 for a device whose speakers are set up as 7.1 or 5.1 (Audio MIDI Setup), else 2: the unit places the pair on any other device.
std::uint32_t device_channels(AudioDeviceID device) {
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device, &kPreferredLayout, 0, nullptr, &size) != noErr || size < offsetof(AudioChannelLayout, mChannelDescriptions)) return 2;
    std::vector<std::uint8_t> bytes(size);
    if (AudioObjectGetPropertyData(device, &kPreferredLayout, 0, nullptr, &size, bytes.data()) != noErr) return 2;
    AudioChannelLayout head{};
    std::memcpy(&head, bytes.data(), offsetof(AudioChannelLayout, mChannelDescriptions));
    if (head.mChannelLayoutTag != kAudioChannelLayoutTag_UseChannelDescriptions) {
        const UInt32 n = AudioChannelLayoutTag_GetNumberOfChannels(head.mChannelLayoutTag);
        return n == 8 || n == 6 ? n : 2;
    }
    bool front = false, center = false, side = false, rear = false;
    for (UInt32 i = 0; i < head.mNumberChannelDescriptions; ++i) {
        AudioChannelDescription d{};
        const std::size_t at = offsetof(AudioChannelLayout, mChannelDescriptions) + i * sizeof d;
        if (at + sizeof d > bytes.size()) break;
        std::memcpy(&d, bytes.data() + at, sizeof d);
        front = front || d.mChannelLabel == kAudioChannelLabel_Left;
        center = center || d.mChannelLabel == kAudioChannelLabel_Center;
        side = side || d.mChannelLabel == kAudioChannelLabel_LeftSurround || d.mChannelLabel == kAudioChannelLabel_LeftSurroundDirect;
        rear = rear || d.mChannelLabel == kAudioChannelLabel_RearSurroundLeft;
    }
    return front && center && side ? (rear ? 8 : 6) : front && center && rear ? 6 : 2;
}

constexpr AudioObjectPropertyAddress kDefaultOutput{kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};

class CoreAudioDevice final : public Device {
public:
    CoreAudioDevice(const DeviceDesc& d, RenderFn render, void* user) : desc_(d), render_(render), user_(user) {}
    ~CoreAudioDevice() override {
        {
            // a notification already on its way waits here, a later one finds no device
            const std::lock_guard lock(listeners_mutex());
            listeners().erase(this);
        }
        if (listening_) AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &kDefaultOutput, &CoreAudioDevice::default_changed, this);
        for (const AudioDeviceID device : watched_) AudioObjectRemovePropertyListener(device, &kPreferredLayout, &CoreAudioDevice::default_changed, this);
        stop();
        if (unit_ != nullptr) {
            AudioUnitUninitialize(unit_);
            AudioComponentInstanceDispose(unit_);
        }
    }

    bool open(std::string& error) {
        mach_timebase_info(&timebase_);
        AudioComponentDescription cd{};
        cd.componentType = kAudioUnitType_Output;
        cd.componentSubType = kAudioUnitSubType_DefaultOutput;
        cd.componentManufacturer = kAudioUnitManufacturer_Apple;
        AudioComponent comp = AudioComponentFindNext(nullptr, &cd);
        if (comp == nullptr || AudioComponentInstanceNew(comp, &unit_) != noErr) { error = "no default output unit"; return false; }
        AudioDeviceID device = 0;
        UInt32 size = sizeof(device);
        if (AudioUnitGetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &device, &size) != noErr || device == 0) { error = "no output device"; return false; }
        Float64 nominal = 0;
        (void)get_property(device, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeOutput, nominal);
        // the mixer runs at the first device's nominal rate; a device switched to later at another rate gets the unit's converter
        const std::uint32_t rate = nominal > 0 ? static_cast<std::uint32_t>(nominal) : (desc_.rate != 0 ? desc_.rate : 48000);
        set_up_ = device_channels(device);
        channels_ = set_up_;
        if (!take_format(rate) && (channels_ <= 2 || !take_pair(rate))) { error = "the output unit refused float32 at " + std::to_string(rate) + " Hz"; return false; }
        {
            const std::lock_guard lock(info_mutex_);
            info_.backend = "coreaudio";
            info_.rate = rate;
        }
        configure(device);
        AURenderCallbackStruct cb{&CoreAudioDevice::callback, this};
        if (AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof(cb)) != noErr) { error = "no render callback"; return false; }
        UInt32 max_frames = 4096;
        (void)AudioUnitSetProperty(unit_, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &max_frames, sizeof(max_frames));
        // a unit may take a layout and refuse to run with it
        if (AudioUnitInitialize(unit_) != noErr && (channels_ <= 2 || !take_pair(rate) || AudioUnitInitialize(unit_) != noErr)) {
            error = "the output unit did not initialise";
            return false;
        }
        {
            const std::lock_guard lock(info_mutex_);
            info_.channels = channels_;
            info_.speakers = layout_mask(channels_);
        }
        Float64 unit_latency = 0;
        UInt32 ls = sizeof(unit_latency);
        if (AudioUnitGetProperty(unit_, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &unit_latency, &ls) == noErr) unit_latency_ = unit_latency;
        refresh_latency();
        {
            const std::lock_guard lock(listeners_mutex());
            listeners().insert(this);
            watch(device);
        }
        listening_ = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &kDefaultOutput, &CoreAudioDevice::default_changed, this) == noErr;
        return true;
    }

    bool start(std::string& error) override {
        if (AudioOutputUnitStart(unit_) != noErr) { error = "the output unit did not start"; return false; }
        running_ = true;
        // the first callback only prepares the I/O thread (its profiler ring, denormal flushing); wait for it before mixing matters
        const std::int64_t until = platform::monotonic_ns() + 500'000'000;
        while (!warmed_.load(std::memory_order_acquire) && platform::monotonic_ns() < until) platform::sleep_ns(1'000'000);
        return true;
    }
    void stop() noexcept override {
        if (running_ && unit_ != nullptr) AudioOutputUnitStop(unit_);
        running_ = false;
    }
    DeviceInfo info() const override {
        const std::lock_guard lock(info_mutex_);
        return info_;
    }

private:
    // float32 in channels_ channels, each named by its speaker: the unit places it on the device's own one
    bool take_format(std::uint32_t rate) {
        AudioStreamBasicDescription f{};
        f.mSampleRate = rate;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        f.mChannelsPerFrame = channels_;
        f.mBitsPerChannel = 32;
        f.mFramesPerPacket = 1;
        f.mBytesPerFrame = 4 * f.mChannelsPerFrame;
        f.mBytesPerPacket = f.mBytesPerFrame;
        if (AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof(f)) != noErr) return false;
        if (channels_ == 2) return true;
        const std::vector<std::uint8_t> layout = channel_layout(layout_mask(channels_));
        return AudioUnitSetProperty(unit_, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Input, 0, layout.data(), static_cast<UInt32>(layout.size())) == noErr;
    }

    // The pair every device plays, in the place of a layout the unit refused; the callback folds to it.
    bool take_pair(std::uint32_t rate) {
        if (!desc_.again) core::emit(core::Severity::Info, "audio", "the output unit refused " + std::to_string(channels_) + " channels: a pair is opened, which the callback folds to");
        (void)AudioUnitSetProperty(unit_, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Input, 0, nullptr, 0);
        channels_ = 2;
        return take_format(rate);
    }

    // Under the listeners' lock: a change of this device's speaker set-up is heard of as well. The listeners go with the object.
    void watch(AudioDeviceID device) {
        if (std::find(watched_.begin(), watched_.end(), device) != watched_.end()) return;
        if (AudioObjectAddPropertyListener(device, &kPreferredLayout, &CoreAudioDevice::default_changed, this) == noErr) watched_.push_back(device);
    }

    // the asked period on a device, its name and the latencies it reports
    void configure(AudioDeviceID device) {
        AudioValueRange range{};
        (void)get_property(device, kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeOutput, range);
        UInt32 frames = std::clamp<UInt32>(desc_.period_frames, static_cast<UInt32>(std::max(range.mMinimum, 1.0)), static_cast<UInt32>(std::max(range.mMaximum, 1.0)));
        const AudioObjectPropertyAddress fa{kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
        (void)AudioObjectSetPropertyData(device, &fa, 0, nullptr, sizeof(frames), &frames);
        UInt32 actual = frames;
        (void)get_property(device, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeOutput, actual);
        UInt32 latency = 0, safety = 0, stream_latency = 0;
        (void)get_property(device, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, latency);
        (void)get_property(device, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput, safety);
        AudioStreamID streams[8] = {};
        UInt32 ssize = sizeof(streams);
        const AudioObjectPropertyAddress sa{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyData(device, &sa, 0, nullptr, &ssize, streams) == noErr && ssize >= sizeof(AudioStreamID))
            (void)get_property(streams[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal, stream_latency);
        Float64 nominal = 0;
        (void)get_property(device, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeOutput, nominal);
        std::string name;
        CFStringRef cf = nullptr;
        if (get_property(device, kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, cf) && cf != nullptr) {
            char buf[256] = {};
            if (CFStringGetCString(cf, buf, sizeof(buf), kCFStringEncodingUTF8)) name = buf;
            CFRelease(cf);
        }
        const std::lock_guard lock(info_mutex_);
        info_.name = name;
        info_.period_frames = actual;
        info_.buffer_frames = actual;
        device_rate_ = nominal > 0 ? nominal : info_.rate;
        presentation_frames_.store(latency + safety + stream_latency, std::memory_order_release);
    }

    void refresh_latency() {
        const std::lock_guard lock(info_mutex_);
        info_.device_latency = static_cast<double>(presentation_frames_.load(std::memory_order_acquire)) / device_rate_ + unit_latency_;
        presentation_ns_.store(static_cast<std::int64_t>(info_.device_latency * 1e9), std::memory_order_release);
    }

    // the default output or its speakers changed: the unit follows a device, which gets the period; another layout, or an object
    // renderer to make for it, is the director's to open
    static OSStatus default_changed(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* self) {
        auto* d = static_cast<CoreAudioDevice*>(self);
        const std::lock_guard lock(listeners_mutex());
        if (!listeners().contains(d)) return noErr;
        AudioDeviceID device = 0;
        if (get_property(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, device) && device != 0) {
            d->configure(device);
            d->refresh_latency();
            d->watch(device);
            if (device_channels(device) != d->set_up_ || d->desc_.objects) d->changed_.store(true, std::memory_order_release);
        }
        return noErr;
    }

    [[nodiscard]] std::int64_t host_to_ns(std::uint64_t host) const noexcept {
        return static_cast<std::int64_t>(static_cast<__uint128_t>(host) * timebase_.numer / timebase_.denom);
    }

    static OSStatus callback(void* self, AudioUnitRenderActionFlags*, const AudioTimeStamp* ts, UInt32, UInt32 frames, AudioBufferList* io) {
        auto* d = static_cast<CoreAudioDevice*>(self);
        if (io == nullptr || io->mNumberBuffers == 0 || io->mBuffers[0].mData == nullptr) return noErr;
        const FlushDenormals ftz;
        if (!d->warmed_.load(std::memory_order_relaxed)) {
            core::prepare_thread();
            for (UInt32 b = 0; b < io->mNumberBuffers; ++b) std::fill_n(static_cast<std::uint8_t*>(io->mBuffers[b].mData), io->mBuffers[b].mDataByteSize, std::uint8_t{0});
            d->warmed_.store(true, std::memory_order_release);
            return noErr;
        }
        std::int64_t output = 0;
        if (ts != nullptr && (ts->mFlags & kAudioTimeStampHostTimeValid) != 0) {
            // the buffer's output time on the host clock, moved onto the monotonic clock, plus the device's presentation latency
            const std::int64_t delta = d->host_to_ns(ts->mHostTime) - d->host_to_ns(mach_absolute_time());
            output = platform::monotonic_ns() + delta + d->presentation_ns_.load(std::memory_order_relaxed);
        }
        d->render_(d->user_, static_cast<float*>(io->mBuffers[0].mData), frames, io->mBuffers[0].mNumberChannels, output);
        return noErr;
    }

    DeviceDesc desc_;
    RenderFn render_;
    void* user_;
    mutable std::mutex info_mutex_;
    DeviceInfo info_;
    mach_timebase_info_data_t timebase_{1, 1};
    AudioComponentInstance unit_ = nullptr;
    std::atomic<std::uint32_t> presentation_frames_{0};
    std::atomic<std::int64_t> presentation_ns_{0};
    Float64 unit_latency_ = 0, device_rate_ = 48000;
    std::atomic<bool> warmed_{false};
    bool running_ = false, listening_ = false;
    std::uint32_t channels_ = 2, set_up_ = 2;  // what the unit takes, and what the first device's speakers are set up as
    std::vector<AudioDeviceID> watched_;       // the default devices so far, whose speaker set-ups are listened to
};

std::unique_ptr<Device> make_coreaudio(const DeviceDesc& d, RenderFn r, void* u, std::string& error) {
    auto dev = std::make_unique<CoreAudioDevice>(d, r, u);
    if (!dev->open(error)) return nullptr;
    return dev;
}

struct Registration {
    Registration() { register_device_backend("coreaudio", &make_coreaudio, true); }
};
const Registration g_registration;

}  // namespace

void link_coreaudio() noexcept {}

}  // namespace jage::audio
