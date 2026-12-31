// Reads an MP4 back through AVFoundation for player.record (manual 26, "Photos and recordings"): one line of what the file holds.
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

long long microseconds(CMTime t) { return CMTIME_IS_NUMERIC(t) ? std::llround(CMTimeGetSeconds(t) * 1e6) : -1; }

NSArray<AVAssetTrack*>* tracks(AVURLAsset* asset, AVMediaType type) {
    __block NSArray<AVAssetTrack*>* found = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [asset loadTracksWithMediaType:type completionHandler:^(NSArray<AVAssetTrack*>* loaded, NSError*) {
        found = loaded;
        dispatch_semaphore_signal(done);
    }];
    (void)dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    return found != nil ? found : @[];
}

// Regions of the test game that hold still, as fractions of the frame: the panel beside its field (sky without the panels), two sky corners.
constexpr std::array<std::array<double, 4>, 3> kRegions{{{0.115, 0.065, 0.16, 0.105}, {0.85, 0.02, 0.98, 0.10}, {0.02, 0.88, 0.12, 0.98}}};
using Means = std::array<std::array<double, 3>, kRegions.size()>;

// Mean B, G, R of each region of top-down BGRA rows.
Means region_means(const std::uint8_t* bgra, std::size_t stride, std::size_t w, std::size_t h) {
    Means m{};
    for (std::size_t r = 0; r < kRegions.size(); ++r) {
        const double fw = static_cast<double>(w), fh = static_cast<double>(h);
        const auto x0 = static_cast<std::size_t>(kRegions[r][0] * fw), y0 = static_cast<std::size_t>(kRegions[r][1] * fh);
        const auto x1 = static_cast<std::size_t>(kRegions[r][2] * fw), y1 = static_cast<std::size_t>(kRegions[r][3] * fh);
        double sum[3] = {};
        for (std::size_t y = y0; y < y1; ++y)
            for (std::size_t x = x0; x < x1; ++x)
                for (int c = 0; c < 3; ++c) sum[c] += bgra[y * stride + x * 4 + static_cast<std::size_t>(c)];
        const double n = static_cast<double>((x1 - x0) * (y1 - y0));
        for (int c = 0; c < 3; ++c) m[r][static_cast<std::size_t>(c)] = sum[c] / n;
    }
    return m;
}

bool png_means(const char* path, Means& out) {
    CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:[NSString stringWithUTF8String:path]], nullptr);
    if (src == nullptr) return false;
    CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
    CFRelease(src);
    if (image == nullptr) return false;
    const std::size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
    std::vector<std::uint8_t> px(w * h * 4);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, space, static_cast<uint32_t>(kCGImageAlphaPremultipliedFirst) | static_cast<uint32_t>(kCGBitmapByteOrder32Little));
    CGColorSpaceRelease(space);
    CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), image);
    CGContextRelease(ctx);
    CGImageRelease(image);
    out = region_means(px.data(), w * 4, w, h);
    return true;
}

// The largest difference of a region's mean channel between decoded frames `at` and the photo, in 8-bit steps.
double compare(AVURLAsset* asset, AVAssetTrack* track, const char* png, const std::vector<long>& at) {
    Means want{};
    if (!png_means(png, want)) return 1e9;
    NSError* err = nil;
    AVAssetReader* reader = [AVAssetReader assetReaderWithAsset:asset error:&err];
    AVAssetReaderTrackOutput* out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:@{(__bridge NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)}];
    if (reader == nil || ![reader canAddOutput:out]) return 1e9;
    [reader addOutput:out];
    if (![reader startReading]) return 1e9;
    double worst = 0;
    std::size_t matched = 0;
    for (long index = 0;; ++index) {
        CMSampleBufferRef sample = [out copyNextSampleBuffer];
        if (sample == nullptr) break;
        if (std::find(at.begin(), at.end(), index) != at.end()) {
            CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const Means got = region_means(static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(pb)), CVPixelBufferGetBytesPerRow(pb), CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb));
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            for (std::size_t r = 0; r < got.size(); ++r)
                for (std::size_t c = 0; c < 3; ++c) worst = std::max(worst, std::fabs(got[r][c] - want[r][c]));
            std::printf("frame %ld regions BGR:", index);
            for (std::size_t r = 0; r < got.size(); ++r) std::printf(" %.0f,%.0f,%.0f (photo %.0f,%.0f,%.0f)", got[r][0], got[r][1], got[r][2], want[r][0], want[r][1], want[r][2]);
            std::printf("\n");
            ++matched;
        }
        CFRelease(sample);
    }
    return matched == at.size() ? worst : 1e9;
}

int probe(const char* path, const char* png, const std::vector<long>& at) {
    AVURLAsset* asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path]] options:nil];
    NSArray<AVAssetTrack*>* video = tracks(asset, AVMediaTypeVideo);
    NSArray<AVAssetTrack*>* audio = tracks(asset, AVMediaTypeAudio);
    if (video.count != 1) {
        std::printf("probe: %s holds %d video tracks\n", path, static_cast<int>(video.count));
        return 1;
    }
    AVAssetTrack* track = video.firstObject;
    NSError* err = nil;
    AVAssetReader* reader = [AVAssetReader assetReaderWithAsset:asset error:&err];
    AVAssetReaderTrackOutput* out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    if (reader == nil || ![reader canAddOutput:out]) {
        std::printf("probe: %s does not read\n", path);
        return 1;
    }
    [reader addOutput:out];
    if (![reader startReading]) {
        std::printf("probe: %s does not read\n", path);
        return 1;
    }
    long frames = 0, sync = 0;
    std::string sync_at;
    for (;;) {
        CMSampleBufferRef sample = [out copyNextSampleBuffer];
        if (sample == nullptr) break;
        const long n = CMSampleBufferGetNumSamples(sample);
        frames += n;
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
        const bool not_sync = attachments != nullptr && CFArrayGetCount(attachments) > 0 &&
                              CFDictionaryGetValue(static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0)), kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue;
        if (n > 0 && !not_sync) {
            ++sync;
            sync_at += (sync_at.empty() ? "" : ",") + std::to_string(frames - n);
        }
        CFRelease(sample);
    }
    const CGSize size = track.naturalSize;
    const double diff = png != nullptr ? compare(asset, track, png, at) : 0.0;
    std::printf("diff=%.1f frames=%ld sync=%ld sync_at=%s width=%d height=%d duration_us=%lld video_us=%lld audio_tracks=%d audio_us=%lld codec=%s\n", diff, frames, sync, sync_at.c_str(), static_cast<int>(size.width), static_cast<int>(size.height),
                microseconds(asset.duration), microseconds(track.timeRange.duration), static_cast<int>(audio.count), audio.count > 0 ? microseconds(audio.firstObject.timeRange.duration) : 0LL,
                track.formatDescriptions.count > 0 && CMFormatDescriptionGetMediaSubType(static_cast<CMFormatDescriptionRef>(track.formatDescriptions.firstObject)) == kCMVideoCodecType_H264 ? "avc1" : "other");
    return reader.status == AVAssetReaderStatusCompleted ? 0 : 1;
}

}  // namespace

// jage_record_probe <file.mp4> [<photo.png> <frame> ...]: with a photo, the still regions of those frames decoded against it (diff=).
int main(int argc, char** argv) {
    if (argc < 2 || argc == 3) {
        std::printf("usage: jage_record_probe <file.mp4> [<photo.png> <frame> ...]\n");
        return 2;
    }
    std::vector<long> at;
    for (int i = 3; i < argc; ++i) at.push_back(std::strtol(argv[i], nullptr, 10));
    @autoreleasepool {
        return probe(argv[1], argc > 2 ? argv[2] : nullptr, at);
    }
}
