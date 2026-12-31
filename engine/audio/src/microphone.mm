#import <AVFoundation/AVFoundation.h>
#include <AudioToolbox/AudioToolbox.h>
#include "capture_ring.hpp"
#include <atomic>

#include "jage/audio/voice.hpp"

namespace jage::audio {
namespace {
class Input final : public Microphone {
public:
    explicit Input(std::string id) : id_(std::move(id)) {}
    ~Input() override {
        if (queue_) {
            AudioQueueStop(queue_, true);
            AudioQueueDispose(queue_, true);
        }
    }

    InputState state() override {
        if (status_ != InputState::Pending) return failed_.load() ? InputState::Unavailable : status_;
        @autoreleasepool {
            if (![NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"])
                return status_ = InputState::Denied;
            const auto access = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
            if (access == AVAuthorizationStatusNotDetermined) {
                if (!asked_) [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL) {}];
                asked_ = true;
                return status_;
            }
            if (access != AVAuthorizationStatusAuthorized) return status_ = InputState::Denied;
            return status_ = begin() ? InputState::Ready : InputState::Unavailable;
        }
    }

    std::uint32_t rate() const override { return 48000; }
    std::size_t read(std::span<float> out) override {
        return ring_.read(out);
    }

private:
    static void receive(void* context, AudioQueueRef queue, AudioQueueBufferRef buffer, const AudioTimeStamp*, UInt32, const AudioStreamPacketDescription*) {
        auto& self = *static_cast<Input*>(context);
        const auto* samples = static_cast<const float*>(buffer->mAudioData);
        (void)self.ring_.push(samples, buffer->mAudioDataByteSize / sizeof(float));
        if (AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr) != noErr) self.failed_.store(true);
    }

    bool begin() {
        const AudioStreamBasicDescription format{48000, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, 4, 1, 4, 1, 32, 0};
        if (AudioQueueNewInput(&format, &receive, this, nullptr, nullptr, 0, &queue_) != noErr) return false;
        if (!id_.empty()) {
            NSString* uid = [NSString stringWithUTF8String:id_.c_str()];
            if (!uid || AudioQueueSetProperty(queue_, kAudioQueueProperty_CurrentDevice, &uid, sizeof(uid)) != noErr) return false;
        }
        for (int i = 0; i < 3; ++i) {
            AudioQueueBufferRef buffer = nullptr;
            if (AudioQueueAllocateBuffer(queue_, 480 * sizeof(float), &buffer) != noErr ||
                AudioQueueEnqueueBuffer(queue_, buffer, 0, nullptr) != noErr) return false;
        }
        return AudioQueueStart(queue_, nullptr) == noErr;
    }

    std::string id_;
    AudioQueueRef queue_ = nullptr;
    InputState status_ = InputState::Pending;
    bool asked_ = false;
    std::atomic<bool> failed_{false};
    CaptureRing ring_;
};
}  // namespace

std::vector<InputDevice> microphones() {
    std::vector<InputDevice> list;
    @autoreleasepool {
        auto* session = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeMicrophone]
                            mediaType:AVMediaTypeAudio position:AVCaptureDevicePositionUnspecified];
        for (AVCaptureDevice* device in session.devices)
            list.push_back({device.uniqueID.UTF8String, device.localizedName.UTF8String});
    }
    return list;
}

std::unique_ptr<Microphone> open_microphone(const std::string& id) { return std::make_unique<Input>(id); }
}  // namespace jage::audio
