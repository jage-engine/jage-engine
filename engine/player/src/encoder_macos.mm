// macOS's hardware encoder (manual 26, "Photos and recordings"): H.264 through VideoToolbox and AAC from the mixer, AVAssetWriter's MP4.
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/capture.hpp"

namespace jage::player::capture {
namespace {

constexpr std::int64_t kFinishWaitNs = 3'000'000'000;
constexpr std::int64_t kAppendWaitNs = 2'000'000'000;
constexpr std::int64_t kAcquireWaitNs = 1'000'000'000;
constexpr int kPoolImages = 8;

std::string rate_text(const RecordingDesc& d) { return d.fps_den == 1 ? std::to_string(d.fps) : std::to_string(d.fps) + "/" + std::to_string(d.fps_den); }
std::string error_text(NSError* e) { return e != nil && e.localizedDescription != nil ? std::string(e.localizedDescription.UTF8String) : std::string("no reason given"); }

// t nanoseconds in units of 1 / scale, rounded to the nearest: a slot's floored start lands on its whole unit.
std::int64_t to_units(std::int64_t t_ns, std::int64_t scale) {
    const __int128 v = static_cast<__int128>(t_ns) * scale;
    return static_cast<std::int64_t>(v >= 0 ? (v + 500'000'000) / 1'000'000'000 : -((-v + 500'000'000) / 1'000'000'000));
}

// Whether VideoToolbox's H.264 encoder takes the size at the rate.
bool encoder_takes(const RecordingDesc& d) {
    VTCompressionSessionRef session = nullptr;
    if (VTCompressionSessionCreate(kCFAllocatorDefault, static_cast<int32_t>(d.width), static_cast<int32_t>(d.height), kCMVideoCodecType_H264, nullptr, nullptr, nullptr, nullptr, nullptr, &session) != noErr ||
        session == nullptr)
        return false;
    const double rate = static_cast<double>(d.fps) / static_cast<double>(d.fps_den);
    OSStatus st = VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel);
    if (st == noErr) st = VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(rate));
    if (st == noErr) st = VTCompressionSessionPrepareToEncodeFrames(session);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    return st == noErr;
}

struct Item {
    CVPixelBufferRef image = nullptr;  // a frame; null: a block of sound
    std::int64_t time_ns = -1;         // monotonic: the frame's present time, the sound's base plus its timestamp
    std::vector<float> samples;        // interleaved, at most two channels
};

class AvEncoder final : public Encoder, public platform::FrameSink {
public:
    ~AvEncoder() override { close(); }

    Status open(const std::string& path, const RecordingDesc& desc, const AudioFormat& audio, std::int64_t clock_base_ns, RecordingDesc& taken, std::string& error) override {
        @autoreleasepool {
            base_ns_ = clock_base_ns;
            path_ = path;
            audio_ = audio;
            if (std::string after; platform::get_fault_switch("JAGE_PLAYER_RECORD_FAIL_AFTER", after)) fail_after_ = std::strtoull(after.c_str(), nullptr, 10);
            channels_ = std::min(audio.channels, 2u);
            if (const std::string_view parent = platform::parent_path(path); !parent.empty()) (void)platform::create_directories(parent);
            (void)platform::remove_file(path);
            // the asked size and rate, else 30 fps, else halved sizes: the first VideoToolbox's encoder takes
            std::vector<RecordingDesc> tries{desc};
            if (desc.fps > 30u * desc.fps_den) {
                tries.push_back(desc);
                tries.back().fps = 30;
                tries.back().fps_den = 1;
            }
            for (RecordingDesc d = tries.back(); d.width >= 256 && d.height >= 256;) {
                d.width = (d.width / 2) & ~1u;
                d.height = (d.height / 2) & ~1u;
                tries.push_back(d);
            }
            const auto found = std::find_if(tries.begin(), tries.end(), encoder_takes);
            if (found == tries.end()) {
                error = "the H.264 encoder refused " + std::to_string(desc.width) + "x" + std::to_string(desc.height) + " at " + rate_text(desc) + " fps and every smaller size";
                return Status::EncoderError;
            }
            taken = *found;
            taken.bitrate = bitrate_for(taken);
            if (taken.width != desc.width || taken.fps != desc.fps || taken.fps_den != desc.fps_den)
                core::emit(core::Severity::Warning, "player", "the H.264 encoder refused " + std::to_string(desc.width) + "x" + std::to_string(desc.height) + " at " + rate_text(desc) + " fps: recording " +
                                                               std::to_string(taken.width) + "x" + std::to_string(taken.height) + " at " + rate_text(taken));
            // a frame is den units of 1 / (fps k), k the least that makes the scale 600 or more
            const std::uint32_t k = std::max(1u, (600u + taken.fps - 1) / taken.fps);
            timescale_ = static_cast<std::int64_t>(taken.fps) * k;
            frame_units_ = static_cast<std::int64_t>(taken.fps_den) * k;

            NSError* err = nil;
            NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
            writer_ = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeMPEG4 error:&err];
            if (writer_ == nil) { error = "AVAssetWriter did not open " + path + ": " + error_text(err); return Status::FileError; }
            writer_.movieTimeScale = static_cast<CMTimeScale>(timescale_);  // the movie's default 600 cut 1.001 s to 1.000
            const double rate = static_cast<double>(taken.fps) / static_cast<double>(taken.fps_den);
            // a sync frame each second's worth of frames; the half frame more keeps 59.94's 60 frames (1.001 s) from a key at the 59th
            const std::uint32_t key_frames = (taken.fps + taken.fps_den - 1) / taken.fps_den;
            NSDictionary* compression = @{
                AVVideoAverageBitRateKey: @(taken.bitrate),
                AVVideoMaxKeyFrameIntervalKey: @(key_frames),
                AVVideoMaxKeyFrameIntervalDurationKey: @((key_frames + 0.5) / rate),
                AVVideoExpectedSourceFrameRateKey: @(rate),
                AVVideoProfileLevelKey: AVVideoProfileLevelH264HighAutoLevel,
                AVVideoAllowFrameReorderingKey: @NO,
            };
            NSDictionary* video_settings = @{
                AVVideoCodecKey: AVVideoCodecTypeH264,
                AVVideoWidthKey: @(taken.width),
                AVVideoHeightKey: @(taken.height),
                AVVideoCompressionPropertiesKey: compression,
                AVVideoColorPropertiesKey: @{AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2, AVVideoTransferFunctionKey: AVVideoTransferFunction_ITU_R_709_2,
                                             AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2},
            };
            if (![writer_ canApplyOutputSettings:video_settings forMediaType:AVMediaTypeVideo]) { error = "AVAssetWriter refused the H.264 settings"; close(); return Status::EncoderError; }
            video_in_ = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:video_settings];
            video_in_.expectsMediaDataInRealTime = YES;
            video_in_.mediaTimeScale = static_cast<CMTimeScale>(timescale_);
            if (![writer_ canAddInput:video_in_]) { error = "AVAssetWriter took no video track"; close(); return Status::EncoderError; }
            [writer_ addInput:video_in_];
            NSDictionary* buffers = @{
                (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
                (__bridge NSString*)kCVPixelBufferWidthKey: @(taken.width),
                (__bridge NSString*)kCVPixelBufferHeightKey: @(taken.height),
                (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey: @YES,
                (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
            };
            adaptor_ = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:video_in_ sourcePixelBufferAttributes:buffers];
            if (audio_.rate != 0) {
                NSDictionary* audio_settings = @{AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @(audio_.rate), AVNumberOfChannelsKey: @(channels_), AVEncoderBitRateKey: @128000};
                if (![writer_ canApplyOutputSettings:audio_settings forMediaType:AVMediaTypeAudio]) { error = "the AAC encoder refused " + std::to_string(audio_.rate) + " Hz"; close(); return Status::EncoderError; }
                audio_in_ = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:audio_settings];
                audio_in_.expectsMediaDataInRealTime = YES;
                if (![writer_ canAddInput:audio_in_]) { error = "AVAssetWriter took no audio track"; close(); return Status::EncoderError; }
                [writer_ addInput:audio_in_];
                AudioStreamBasicDescription asbd{};
                asbd.mSampleRate = audio_.rate;
                asbd.mFormatID = kAudioFormatLinearPCM;
                asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
                asbd.mBytesPerPacket = asbd.mBytesPerFrame = static_cast<UInt32>(sizeof(float) * channels_);
                asbd.mFramesPerPacket = 1;
                asbd.mChannelsPerFrame = channels_;
                asbd.mBitsPerChannel = 32;
                if (CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, 0, nullptr, 0, nullptr, nullptr, &audio_format_) != noErr) { error = "no PCM format for the AAC encoder"; close(); return Status::EncoderError; }
            }
            NSDictionary* pool = @{(__bridge NSString*)kCVPixelBufferPoolMinimumBufferCountKey: @3};
            if (CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)pool, (__bridge CFDictionaryRef)buffers, &pool_) != kCVReturnSuccess || pool_ == nullptr) {
                error = "no IOSurface pixel buffer pool of " + std::to_string(taken.width) + "x" + std::to_string(taken.height);
                close();
                return Status::EncoderError;
            }
            aux_ = @{(__bridge NSString*)kCVPixelBufferPoolAllocationThresholdKey: @(kPoolImages)};
            if (![writer_ startWriting]) { error = "AVAssetWriter did not start: " + error_text(writer_.error); close(); return Status::FileError; }
            [writer_ startSessionAtSourceTime:kCMTimeZero];
            writing_ = true;
            running_.store(true);
            if (!platform::start_thread_with_stack(platform::ThreadKind::Work, 512 * 1024, &AvEncoder::writer_main, this, thread_)) { error = "the encoder's thread did not start"; close(); return Status::EncoderError; }
            core::emit(core::Severity::Info, "player", "recording " + std::to_string(taken.width) + "x" + std::to_string(taken.height) + " at " + rate_text(taken) + " fps, " +
                                                        std::to_string(taken.bitrate / 1000) + " kbit/s" + (audio_.rate != 0 ? ", AAC " + std::to_string(audio_.rate) + " Hz" : std::string()) + " to " + path);
            return Status::Ok;
        }
    }

    platform::NativeSurface surface() const noexcept override {
        platform::NativeSurface s;
        s.sink = const_cast<AvEncoder*>(this);
        return s;
    }

    void frame(std::int64_t pts_ns, std::int64_t paused_ns, bool stamped) override {
        (void)pts_ns;
        (void)paused_ns;
        (void)stamped;
        frames_sent_.fetch_add(1, std::memory_order_relaxed);
    }

    void audio(std::span<const float> samples, std::uint32_t rate, std::uint32_t channels, std::int64_t pts_ns) override {
        if (audio_in_ == nil || rate != audio_.rate || channels < channels_) return;
        Item it;
        it.time_ns = base_ns_ + pts_ns;
        it.samples.reserve(samples.size() / channels * channels_);
        for (std::size_t i = 0; i + channels <= samples.size(); i += channels)
            for (std::uint32_t c = 0; c < channels_; ++c) it.samples.push_back(std::clamp(samples[i + c], -1.0f, 1.0f));
        push(std::move(it));
    }

    Status poll(std::string& error) override {
        if (!failed_.load(std::memory_order_acquire)) return Status::Ok;
        std::lock_guard lock(mutex_);
        error = error_;
        return Status::EncoderError;
    }

    Status finish(std::string& error) override {
        if (!writing_) return Status::Ok;
        // the frames the GPU still draws reach the writer before its end
        const std::int64_t until = platform::monotonic_ns() + kFinishWaitNs / 6;
        while (returned_.load() < acquired_.load() && !failed_.load() && platform::monotonic_ns() < until) platform::sleep_ns(2'000'000);
        stop_thread();
        writing_ = false;
        Status s = Status::Ok;
        @autoreleasepool {
            const bool failed = failed_.load();
            if (failed) {
                std::lock_guard lock(mutex_);
                error = error_;
                s = Status::EncoderError;
            }
            if (last_video_ < 0 || writer_.status != AVAssetWriterStatusWriting) {
                // nothing to keep: cancelWriting deletes a writing file, a failed writer's stub goes here
                [writer_ cancelWriting];
                (void)platform::remove_file(path_);
                if (!failed) {
                    error = last_video_ < 0 ? "the encoder gave no output: the file holds no frame" : "AVAssetWriter stopped: " + error_text(writer_.error);
                    s = Status::EncoderError;
                }
            } else {
                // a failure with a healthy writer keeps the file up to it, as Android's muxer does
                [video_in_ markAsFinished];
                if (audio_in_ != nil) [audio_in_ markAsFinished];
                [writer_ endSessionAtSourceTime:CMTimeMake(last_video_ + frame_units_, static_cast<int32_t>(timescale_))];
                dispatch_semaphore_t done = dispatch_semaphore_create(0);
                [writer_ finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
                if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, kFinishWaitNs)) != 0) {
                    if (!failed) error = "AVAssetWriter did not finish the file in 3 s";
                    s = failed ? s : Status::FileError;
                } else if (writer_.status != AVAssetWriterStatusCompleted) {
                    if (!failed) error = "AVAssetWriter did not finish the file: " + error_text(writer_.error);
                    s = failed ? s : Status::FileError;
                }
            }
        }
        const std::uint64_t drawn = presented_.load();
        if (video_samples_ < drawn)
            core::emit(core::Severity::Warning, "player", "recording " + path_ + ": " + std::to_string(drawn - video_samples_) + " of " + std::to_string(drawn) + " frames the GPU drew did not reach the file");
        core::emit(core::Severity::Info, "player", "recording finished: " + std::to_string(video_samples_) + " video samples of " + std::to_string(frames_sent_.load()) + " frames sent, " +
                                                    std::to_string(audio_samples_) + " audio samples");
        return s;
    }

    void* acquire() override {
        if (closed_.load(std::memory_order_acquire) || pool_ == nullptr) return nullptr;
        // every image out: the frame waits for the writer, as a FIFO swapchain waits for its consumer
        const std::int64_t until = platform::monotonic_ns() + kAcquireWaitNs;
        for (;;) {
            CVPixelBufferRef pb = nullptr;
            const CVReturn rc = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool_, (__bridge CFDictionaryRef)aux_, &pb);
            if (rc == kCVReturnSuccess && pb != nullptr) {
                acquired_.fetch_add(1, std::memory_order_relaxed);
                CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                return pb;
            }
            if (rc != kCVReturnWouldExceedAllocationThreshold || failed_.load() || platform::monotonic_ns() >= until) return nullptr;
            platform::sleep_ns(1'000'000);
        }
    }

    void present(void* image, std::int64_t time_ns) override {
        Item it;
        it.image = static_cast<CVPixelBufferRef>(image);
        it.time_ns = time_ns;
        presented_.fetch_add(1, std::memory_order_relaxed);
        push(std::move(it));
        returned_.fetch_add(1, std::memory_order_release);
    }

    void discard(void* image) override {
        CVPixelBufferRelease(static_cast<CVPixelBufferRef>(image));
        returned_.fetch_add(1, std::memory_order_release);
    }

private:
    void push(Item it) {
        {
            std::lock_guard lock(mutex_);
            if (!closed_.load(std::memory_order_relaxed)) {
                queue_.push_back(std::move(it));
                it.image = nullptr;
            }
        }
        if (it.image != nullptr) CVPixelBufferRelease(it.image);
        wake_.notify_one();
    }

    static void writer_main(void* self) {
        platform::set_current_thread_name("jage-encoder");
        static_cast<AvEncoder*>(self)->writer_loop();
    }

    void writer_loop() {
        std::vector<Item> early;  // sound before the first frame, which sets the file's zero
        for (;;) {
            Item it;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return !queue_.empty() || !running_.load(); });
                if (queue_.empty()) break;
                it = std::move(queue_.front());
                queue_.pop_front();
            }
            @autoreleasepool {
                if (failed_.load()) {
                    if (it.image != nullptr) CVPixelBufferRelease(it.image);
                    continue;
                }
                if (it.image == nullptr) {
                    if (origin_ns_ < 0) early.push_back(std::move(it));
                    else append_audio(it);
                    continue;
                }
                if (origin_ns_ < 0) origin_ns_ = it.time_ns >= 0 ? it.time_ns : platform::monotonic_ns();
                append_video(it);
                for (Item& e : early) append_audio(e);
                early.clear();
            }
        }
    }

    // Until the input takes more or the wait ends; false fails the recording.
    bool ready(AVAssetWriterInput* input, const char* what) {
        const std::int64_t until = platform::monotonic_ns() + kAppendWaitNs;
        while (!input.readyForMoreMediaData) {
            if (writer_.status != AVAssetWriterStatusWriting) return fail("AVAssetWriter stopped: " + error_text(writer_.error));
            if (platform::monotonic_ns() >= until) return fail(std::string("AVAssetWriter took no ") + what + " in 2 s");
            platform::sleep_ns(1'000'000);
        }
        return true;
    }

    void append_video(Item& it) {
        const std::int64_t units = it.time_ns >= 0 ? to_units(it.time_ns - origin_ns_, timescale_) : last_video_ + frame_units_;
        if (units <= last_video_ || !ready(video_in_, "frame")) {
            CVPixelBufferRelease(it.image);
            return;
        }
        const BOOL ok = [adaptor_ appendPixelBuffer:it.image withPresentationTime:CMTimeMake(units, static_cast<int32_t>(timescale_))];
        CVPixelBufferRelease(it.image);
        if (!ok) { (void)fail("AVAssetWriter did not take a frame: " + error_text(writer_.error)); return; }
        last_video_ = units;
        ++video_samples_;
        if (fail_after_ != 0 && video_samples_ == fail_after_) (void)fail("the fault switch JAGE_PLAYER_RECORD_FAIL_AFTER failed the writer after " + std::to_string(fail_after_) + " frames");
    }

    void append_audio(Item& it) {
        std::int64_t start = to_units(it.time_ns - origin_ns_, audio_.rate);
        std::size_t skip = 0;  // sound before the file's zero is left out
        if (start < 0) {
            skip = static_cast<std::size_t>(-start) * channels_;
            start = 0;
        }
        if (skip >= it.samples.size() || !ready(audio_in_, "sound")) return;
        const std::size_t bytes = (it.samples.size() - skip) * sizeof(float);
        const auto frames = static_cast<CMItemCount>((it.samples.size() - skip) / channels_);
        CMBlockBufferRef block = nullptr;
        CMSampleBufferRef sample = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, bytes, kCFAllocatorDefault, nullptr, 0, bytes, kCMBlockBufferAssureMemoryNowFlag, &block);
        if (st == noErr) st = CMBlockBufferReplaceDataBytes(it.samples.data() + skip, block, 0, bytes);
        if (st == noErr) st = CMAudioSampleBufferCreateReadyWithPacketDescriptions(kCFAllocatorDefault, block, audio_format_, frames, CMTimeMake(start, static_cast<int32_t>(audio_.rate)), nullptr, &sample);
        if (st == noErr && ![audio_in_ appendSampleBuffer:sample]) st = -1;
        if (sample != nullptr) CFRelease(sample);
        if (block != nullptr) CFRelease(block);
        if (st != noErr) { (void)fail("AVAssetWriter did not take a block of sound: " + error_text(writer_.error)); return; }
        ++audio_samples_;
    }

    bool fail(const std::string& what) {
        std::lock_guard lock(mutex_);
        if (!failed_.exchange(true)) {
            error_ = what;
            core::emit(core::Severity::Error, "player", "recording: " + what);
        }
        return false;
    }

    void stop_thread() {
        {
            std::lock_guard lock(mutex_);
            closed_.store(true, std::memory_order_release);
            running_.store(false);
        }
        wake_.notify_all();
        if (thread_.joinable) platform::join_thread(thread_);
        std::lock_guard lock(mutex_);
        for (Item& it : queue_)
            if (it.image != nullptr) CVPixelBufferRelease(it.image);
        queue_.clear();
    }

    void close() {
        stop_thread();
        @autoreleasepool {
            if (writing_) {
                [writer_ cancelWriting];
                writing_ = false;
            }
            writer_ = nil;
            video_in_ = nil;
            audio_in_ = nil;
            adaptor_ = nil;
            aux_ = nil;
        }
        if (audio_format_ != nullptr) { CFRelease(audio_format_); audio_format_ = nullptr; }
        if (pool_ != nullptr) { CVPixelBufferPoolRelease(pool_); pool_ = nullptr; }
    }

    AVAssetWriter* writer_ = nil;
    AVAssetWriterInput* video_in_ = nil;
    AVAssetWriterInput* audio_in_ = nil;
    AVAssetWriterInputPixelBufferAdaptor* adaptor_ = nil;
    NSDictionary* aux_ = nil;
    CMAudioFormatDescriptionRef audio_format_ = nullptr;
    CVPixelBufferPoolRef pool_ = nullptr;
    AudioFormat audio_;
    std::uint32_t channels_ = 0;
    std::int64_t base_ns_ = 0, timescale_ = 600, frame_units_ = 20;
    bool writing_ = false;
    platform::ThreadHandle thread_;
    std::atomic<bool> running_{false}, closed_{false}, failed_{false};
    std::atomic<std::uint64_t> frames_sent_{0}, acquired_{0}, presented_{0}, returned_{0};
    std::string path_;
    std::uint64_t fail_after_ = 0;
    std::mutex mutex_;  // the queue, the error
    std::condition_variable wake_;
    std::deque<Item> queue_;
    std::string error_;
    // the writer thread's, read by finish after it joined
    std::int64_t origin_ns_ = -1, last_video_ = -1;
    std::uint64_t video_samples_ = 0, audio_samples_ = 0;
};

}  // namespace

std::unique_ptr<Encoder> create_platform_encoder() { return std::make_unique<AvEncoder>(); }

}  // namespace jage::player::capture
