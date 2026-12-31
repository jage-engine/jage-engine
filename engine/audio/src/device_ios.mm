// RemoteIO for iOS (manual chapter 30, "Movie sound"): the audio session is activated here, and the unit starts again after an interruption, a route change and a reset of the media services.
#include <mach/mach_time.h>

#include <algorithm>
#include <cmath>
#include <mutex>

#import <AVFAudio/AVFAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

#include "jage/audio/device.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {
class MobileOutput;
// Held by the notification blocks: one that runs beside the destructor finds the device gone.
struct Link {
    std::recursive_mutex lock;  // the session may notify inside its own calls
    MobileOutput* device = nullptr;
};

class MobileOutput final : public Device {
public:
    MobileOutput(const DeviceDesc& desc, RenderFn render, void* user) : render_(render), user_(user) {
        mach_timebase_info(&scale_);
        info_.backend = "coreaudio";
        info_.name = "RemoteIO";
        info_.rate = desc.rate ? desc.rate : 48000;
        info_.period_frames = std::max<std::uint32_t>(desc.period_frames, 32);
        wanted_period_ = static_cast<double>(info_.period_frames) / info_.rate;
        link_->device = this;
    }
    ~MobileOutput() override {
        for (id observer in observers_) [NSNotificationCenter.defaultCenter removeObserver:observer];
        const std::lock_guard guard(link_->lock);
        link_->device = nullptr;
        drop();
    }
    bool open() {
        const std::lock_guard guard(link_->lock);
        if (!make()) return false;
        watch(AVAudioSessionInterruptionNotification, [](MobileOutput& d, NSDictionary* about) {
            const auto type = [about[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue];
            if (type == AVAudioSessionInterruptionTypeBegan) d.pause();
            else d.resume();
        });
        watch(AVAudioSessionRouteChangeNotification, [](MobileOutput& d, NSDictionary*) {
            if (!d.suspended() && !d.running()) d.resume();
        });
        watch(AVAudioSessionMediaServicesWereResetNotification, [](MobileOutput& d, NSDictionary*) {
            d.drop();
            d.resume();
        });
        // an interruption that ended while the application was away sends no end
        watch(@"UIApplicationDidBecomeActiveNotification", [](MobileOutput& d, NSDictionary*) {
            if (d.suspended() || !d.running()) d.resume();
        });
        return true;
    }
    bool start(std::string& error) override {
        const std::lock_guard guard(link_->lock);
        wanted_ = true;
        if (resume() || suspended()) return true;
        error = "RemoteIO did not start";
        wanted_ = false;
        return false;
    }
    void stop() noexcept override {
        const std::lock_guard guard(link_->lock);
        wanted_ = false;
        if (unit_ != nullptr) AudioOutputUnitStop(unit_);
    }
    DeviceInfo info() const override {
        const std::lock_guard guard(link_->lock);
        DeviceInfo now = info_;
        now.period_frames = std::max(now.period_frames, largest_.load(std::memory_order_relaxed));
        return now;
    }
    bool suspended() const noexcept override { return interrupted_.load(std::memory_order_acquire); }

private:
    static OSStatus fill(void* ptr, AudioUnitRenderActionFlags*, const AudioTimeStamp* stamp, UInt32, UInt32 frames, AudioBufferList* data) {
        auto& self = *static_cast<MobileOutput*>(ptr);
        if (!data || data->mNumberBuffers != 1 || !data->mBuffers[0].mData || frames > data->mBuffers[0].mDataByteSize / 8) return kAudio_ParamError;
        const FlushDenormals flush;
        if (frames > self.largest_.load(std::memory_order_relaxed)) self.largest_.store(frames, std::memory_order_relaxed);
        std::int64_t output = 0;
        if ((stamp->mFlags & kAudioTimeStampHostTimeValid) != 0) {
            const auto delta = static_cast<std::int64_t>(stamp->mHostTime) - static_cast<std::int64_t>(mach_absolute_time());
            output = platform::monotonic_ns() + delta * self.scale_.numer / self.scale_.denom;
        }
        self.render_(self.user_, static_cast<float*>(data->mBuffers[0].mData), frames, 2, output);
        return noErr;
    }
    void watch(NSNotificationName name, void (*act)(MobileOutput&, NSDictionary*)) {
        const std::shared_ptr<Link> link = link_;
        [observers_ addObject:[NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification* note) {
            const std::lock_guard guard(link->lock);
            if (link->device != nullptr) act(*link->device, note.userInfo);
        }]];
    }
    bool make() {
        const AudioComponentDescription type{kAudioUnitType_Output, kAudioUnitSubType_RemoteIO, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent component = AudioComponentFindNext(nullptr, &type);
        if (component == nullptr || AudioComponentInstanceNew(component, &unit_) != noErr) { unit_ = nullptr; return false; }
        const AudioStreamBasicDescription format{static_cast<double>(info_.rate), kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, 8, 1, 8, 2, 32, 0};
        const AURenderCallbackStruct callback{fill, this};
        if (AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof(format)) == noErr &&
            AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof(callback)) == noErr &&
            AudioUnitInitialize(unit_) == noErr) return true;
        drop();
        return false;
    }
    void drop() noexcept {
        if (unit_ == nullptr) return;
        AudioOutputUnitStop(unit_);
        AudioUnitUninitialize(unit_);
        AudioComponentInstanceDispose(unit_);
        unit_ = nullptr;
    }
    bool running() const noexcept {
        UInt32 on = 0, size = sizeof(on);
        return unit_ != nullptr && AudioUnitGetProperty(unit_, kAudioOutputUnitProperty_IsRunning, kAudioUnitScope_Global, 0, &on, &size) == noErr && on != 0;
    }
    void pause() noexcept {
        if (!wanted_) return;
        interrupted_.store(true, std::memory_order_release);
        alive_.store(false, std::memory_order_release);
        if (unit_ != nullptr) AudioOutputUnitStop(unit_);
    }
    // False while the session belongs to a call: the next end of an interruption or return to the front tries again.
    bool resume() {
        if (!wanted_) return false;
        AVAudioSession* session = AVAudioSession.sharedInstance;
        (void)[session setPreferredIOBufferDuration:wanted_period_ error:nil];
        NSError* reason = nil;
        if (![session setActive:YES error:&reason]) {
            pause();
            core::emit(core::Severity::Info, "audio", std::string("the audio session stays with another application: ") + (reason != nil ? reason.localizedDescription.UTF8String : "no reason given"));
            return false;
        }
        // a unit the media services could not give after their reset is asked for again
        if ((unit_ == nullptr && !make()) || AudioOutputUnitStart(unit_) != noErr) {
            interrupted_.store(false, std::memory_order_release);
            alive_.store(false, std::memory_order_release);
            core::emit(core::Severity::Warning, "audio", "RemoteIO did not start");
            return false;
        }
        info_.period_frames = std::max<std::uint32_t>(core::saturate_cast<std::uint32_t>(std::ceil(session.IOBufferDuration * info_.rate)), 1);
        info_.device_latency = session.outputLatency;
        interrupted_.store(false, std::memory_order_release);
        alive_.store(true, std::memory_order_release);
        return true;
    }

    std::shared_ptr<Link> link_ = std::make_shared<Link>();
    NSMutableArray* observers_ = [NSMutableArray array];
    AudioUnit unit_ = nullptr;
    RenderFn render_;
    void* user_;
    DeviceInfo info_;
    double wanted_period_ = 0;
    mach_timebase_info_data_t scale_{};
    bool wanted_ = false;
    std::atomic<bool> interrupted_{false};
    std::atomic<std::uint32_t> largest_{0};  // frames of the largest callback, which the session's own figure may understate
};
}  // namespace

std::unique_ptr<Device> open_mobile(const DeviceDesc& desc, RenderFn render, void* user, std::string& error) {
    auto output = std::make_unique<MobileOutput>(desc, render, user);
    if (!output->open()) { error = "cannot open RemoteIO"; return {}; }
    return output;
}
}  // namespace jage::audio
