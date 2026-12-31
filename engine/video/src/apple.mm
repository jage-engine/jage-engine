#include "jage/video/video.hpp"
#import <AVFoundation/AVFoundation.h>
#import <Accelerate/Accelerate.h>
#include <cmath>
#include "jage/core/saturate.hpp"

namespace jage::video {
namespace {
class Apple final : public Decoder {
    AVURLAsset* asset_ = nil;
    AVAssetTrack* track_ = nil;
    AVAssetReader* reader_ = nil;
    AVAssetReaderTrackOutput* output_ = nil;
    Info info_;
    static bool fail(NSError* reason, std::string& error) {
        error = reason ? reason.localizedDescription.UTF8String : "AVFoundation could not read track";
        return false;
    }
    bool audio(AVAssetTrack* track, jage::assets::AudioClip& sound, std::string& error) {
        NSError* reason = nil;
        AVAssetReader* reader = [[AVAssetReader alloc] initWithAsset:asset_ error:&reason];
        NSDictionary* settings = @{AVFormatIDKey:@(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey:@32,
            AVLinearPCMIsFloatKey:@YES, AVLinearPCMIsNonInterleaved:@NO, AVNumberOfChannelsKey:@2, AVSampleRateKey:@48000};
        AVAssetReaderTrackOutput* output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:settings];
        if (![reader canAddOutput:output]) return fail(reason, error);
        [reader addOutput:output];
        if (![reader startReading]) return fail(reader.error, error);
        sound.sample_rate = 48000;
        sound.channels = 2;
        for (;;) @autoreleasepool {
            if (stopped()) { [reader cancelReading]; return false; }
            CMSampleBufferRef sample = [output copyNextSampleBuffer];
            if (!sample) break;
            CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
            const auto time = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample));
            const std::size_t bytes = block ? CMBlockBufferGetDataLength(block) : 0;
            const bool valid = std::isfinite(time) && time >= -1 && time <= 601 && bytes && bytes <= (4u << 20) && bytes % 8 == 0;
            const std::size_t index = valid && time > 0 ? jage::core::saturate_cast<std::size_t>(std::round(time * 48000)) * 2 : 0;
            if (valid) sound.samples.resize(index + bytes / sizeof(float));
            const bool ok = valid && CMBlockBufferCopyDataBytes(block, 0, bytes, sound.samples.data() + index) == noErr;
            CFRelease(sample);
            if (!ok) return fail(reader.error, error);
        }
        return reader.status == AVAssetReaderStatusCompleted || fail(reader.error, error);
    }
public:
    bool open(const std::string& path, Info& info, jage::assets::AudioClip& sound, std::string& error) override {
        @autoreleasepool {
            NSString* name = [NSString stringWithUTF8String:path.c_str()];
            if (!name.length) return fail(nil, error);
            asset_ = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:name] options:nil];
            track_ = [asset_ tracksWithMediaType:AVMediaTypeVideo].firstObject;
            AVAssetTrack* audioTrack = [asset_ tracksWithMediaType:AVMediaTypeAudio].firstObject;
            if (!track_) return fail(nil, error);
            const auto size = track_.naturalSize;
            if (!(size.width > 0 && size.width <= 4096 && size.height > 0 && size.height <= 4096)) return fail(nil, error);
            info_ = {static_cast<std::uint32_t>(size.width), static_cast<std::uint32_t>(size.height),
                     static_cast<double>(track_.nominalFrameRate), CMTimeGetSeconds(asset_.duration), audioTrack != nil};
            if (!info_.valid()) return fail(nil, error);
            info = info_;
            return (!audioTrack || audio(audioTrack, sound, error)) && seek(0, error);
        }
    }
    bool seek(double seconds, std::string& error) override {
        @autoreleasepool {
            [reader_ cancelReading];
            NSError* reason = nil;
            reader_ = [[AVAssetReader alloc] initWithAsset:asset_ error:&reason];
            output_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track_
                outputSettings:@{(__bridge NSString*)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_32BGRA)}];
            output_.alwaysCopiesSampleData = NO;
            if (![reader_ canAddOutput:output_]) return fail(reason, error);
            [reader_ addOutput:output_];
            if (seconds > 0) reader_.timeRange = CMTimeRangeFromTimeToTime(CMTimeMakeWithSeconds(seconds, 60000), asset_.duration);
            return [reader_ startReading] || fail(reader_.error, error);
        }
    }
    bool read(Frame& frame, std::string& error) override {
        @autoreleasepool {
            CMSampleBufferRef sample = [output_ copyNextSampleBuffer];
            if (!sample) return reader_.status == AVAssetReaderStatusCompleted ? false : fail(reader_.error, error);
            frame.pts = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample));
            CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
            const auto w = info_.width, h = info_.height;
            bool ok = image && CVPixelBufferGetWidth(image) == w && CVPixelBufferGetHeight(image) == h &&
                CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess;
            if (ok) {
                frame.rgba.resize(w * h * 4u);
                vImage_Buffer source{CVPixelBufferGetBaseAddress(image), h, w, CVPixelBufferGetBytesPerRow(image)};
                vImage_Buffer dest{frame.rgba.data(), h, w, w * 4u};
                const std::uint8_t order[] = {2, 1, 0, 3};
                ok = vImagePermuteChannels_ARGB8888(&source, &dest, order, kvImageDoNotTile) == kvImageNoError;
                CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            }
            CFRelease(sample);
            return ok || fail(reader_.error, error);
        }
    }
};
}
std::unique_ptr<Decoder> platform_decoder() { return std::make_unique<Apple>(); }
}  // namespace jage::video
