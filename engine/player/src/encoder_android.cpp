// Android's hardware encoder (manual 26, "Photos and recordings"): H.264 from an input surface, AAC from the mixer, MediaMuxer's MP4.
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include <android/api-level.h>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/capture.hpp"

namespace jage::player::capture {
namespace {

std::string rate_text(const RecordingDesc& d) { return d.fps_den == 1 ? std::to_string(d.fps) : std::to_string(d.fps) + "/" + std::to_string(d.fps_den); }

constexpr std::int32_t kColorFormatSurface = 0x7F000789;  // MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface
constexpr std::uint32_t kBufferKeyFrame = 1;
constexpr std::int64_t kFinishWaitNs = 3'000'000'000;

struct Sample {
    int track = 0;  // 0 video, 1 audio
    std::vector<std::uint8_t> data;
    AMediaCodecBufferInfo info{};
};

struct MediaCodec26Api {
    media_status_t (*create_input_surface)(AMediaCodec*, ANativeWindow**) = nullptr;
    media_status_t (*set_parameters)(AMediaCodec*, const AMediaFormat*) = nullptr;
    media_status_t (*signal_end_of_input_stream)(AMediaCodec*) = nullptr;
    [[nodiscard]] bool available() const noexcept { return create_input_surface != nullptr && set_parameters != nullptr && signal_end_of_input_stream != nullptr; }
};

const MediaCodec26Api& media_codec_26() noexcept {
    static const MediaCodec26Api api = [] {
        MediaCodec26Api a;
        if (android_get_device_api_level() < kAndroidEncoderMinApi) return a;
        a.create_input_surface = reinterpret_cast<decltype(a.create_input_surface)>(::dlsym(RTLD_DEFAULT, "AMediaCodec_createInputSurface"));
        a.set_parameters = reinterpret_cast<decltype(a.set_parameters)>(::dlsym(RTLD_DEFAULT, "AMediaCodec_setParameters"));
        a.signal_end_of_input_stream = reinterpret_cast<decltype(a.signal_end_of_input_stream)>(::dlsym(RTLD_DEFAULT, "AMediaCodec_signalEndOfInputStream"));
        return a;
    }();
    return api;
}

class MediaEncoder final : public Encoder {
public:
    ~MediaEncoder() override { close(); }

    Status open(const std::string& path, const RecordingDesc& desc, const AudioFormat& audio, std::int64_t clock_base_ns, RecordingDesc& taken, std::string& error) override {
        if (!media_codec_26().available()) { error = "recording needs Android 8.0"; return Status::NoEncoder; }
        base_ns_ = clock_base_ns;
        audio_ = audio;
        if (const std::string_view parent = platform::parent_path(path); !parent.empty()) (void)platform::create_directories(parent);
        fd_ = ::open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0644);
        if (fd_ < 0) { error = "cannot create " + path; return Status::FileError; }
        muxer_ = AMediaMuxer_new(fd_, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        if (muxer_ == nullptr) { error = "MediaMuxer did not open " + path; close(); return Status::FileError; }
        // the asked size and rate, else 30 fps, else halved sizes: what the encoder's configure takes (its capability query needs API 36)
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
        media_status_t vc = AMEDIA_ERROR_UNKNOWN;
        for (const RecordingDesc& d : tries) {
            if (video_ != nullptr) AMediaCodec_delete(video_);
            video_ = AMediaCodec_createEncoderByType("video/avc");
            if (video_ == nullptr) { error = "the device has no H.264 encoder"; close(); return Status::EncoderError; }
            taken = d;
            taken.bitrate = bitrate_for(d);
            AMediaFormat* vf = AMediaFormat_new();
            AMediaFormat_setString(vf, AMEDIAFORMAT_KEY_MIME, "video/avc");
            AMediaFormat_setInt32(vf, AMEDIAFORMAT_KEY_WIDTH, static_cast<std::int32_t>(d.width));
            AMediaFormat_setInt32(vf, AMEDIAFORMAT_KEY_HEIGHT, static_cast<std::int32_t>(d.height));
            AMediaFormat_setInt32(vf, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormatSurface);
            AMediaFormat_setInt32(vf, AMEDIAFORMAT_KEY_BIT_RATE, static_cast<std::int32_t>(taken.bitrate));
            if (d.fps_den == 1) AMediaFormat_setInt32(vf, AMEDIAFORMAT_KEY_FRAME_RATE, static_cast<std::int32_t>(d.fps));
            else AMediaFormat_setFloat(vf, AMEDIAFORMAT_KEY_FRAME_RATE, static_cast<float>(static_cast<double>(d.fps) / static_cast<double>(d.fps_den)));
            AMediaFormat_setInt32(vf, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
            vc = AMediaCodec_configure(video_, vf, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
            AMediaFormat_delete(vf);
            if (vc == AMEDIA_OK) break;
        }
        if (vc != AMEDIA_OK) {
            error = "the H.264 encoder refused " + std::to_string(desc.width) + "x" + std::to_string(desc.height) + " at " + rate_text(desc) + " fps and every smaller size (media_status " + std::to_string(static_cast<int>(vc)) + ")";
            close();
            return Status::EncoderError;
        }
        if (taken.width != desc.width || taken.fps != desc.fps || taken.fps_den != desc.fps_den)
            core::emit(core::Severity::Warning, "player", "the H.264 encoder refused " + std::to_string(desc.width) + "x" + std::to_string(desc.height) + " at " + rate_text(desc) + " fps: recording " +
                                                           std::to_string(taken.width) + "x" + std::to_string(taken.height) + " at " + rate_text(taken));
        // after configure and before start (NdkMediaCodec.h)
        if (media_codec_26().create_input_surface(video_, &window_) != AMEDIA_OK || window_ == nullptr) { error = "the H.264 encoder gave no input surface"; close(); return Status::EncoderError; }
        if (audio_.rate != 0) {
            audio_codec_ = AMediaCodec_createEncoderByType("audio/mp4a-latm");
            if (audio_codec_ == nullptr) { error = "the device has no AAC encoder"; close(); return Status::EncoderError; }
            AMediaFormat* af = AMediaFormat_new();
            AMediaFormat_setString(af, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
            AMediaFormat_setInt32(af, AMEDIAFORMAT_KEY_SAMPLE_RATE, static_cast<std::int32_t>(audio_.rate));
            AMediaFormat_setInt32(af, AMEDIAFORMAT_KEY_CHANNEL_COUNT, static_cast<std::int32_t>(std::min(audio_.channels, 2u)));
            AMediaFormat_setInt32(af, AMEDIAFORMAT_KEY_BIT_RATE, 128'000);
            AMediaFormat_setInt32(af, AMEDIAFORMAT_KEY_AAC_PROFILE, 2);  // AAC LC
            AMediaFormat_setInt32(af, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 16384);
            const media_status_t ac = AMediaCodec_configure(audio_codec_, af, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
            AMediaFormat_delete(af);
            if (ac != AMEDIA_OK) { error = "the AAC encoder refused " + std::to_string(audio_.rate) + " Hz"; close(); return Status::EncoderError; }
        }
        if (AMediaCodec_start(video_) != AMEDIA_OK || (audio_codec_ != nullptr && AMediaCodec_start(audio_codec_) != AMEDIA_OK)) { error = "the encoder did not start"; close(); return Status::EncoderError; }
        started_codecs_ = true;
        running_.store(true);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, 256 * 1024, &MediaEncoder::drain_main, this, thread_)) { error = "the encoder's thread did not start"; close(); return Status::EncoderError; }
        core::emit(core::Severity::Info, "player", "recording " + std::to_string(taken.width) + "x" + std::to_string(taken.height) + " at " + rate_text(taken) + " fps, " +
                                                    std::to_string(taken.bitrate / 1000) + " kbit/s" + (audio_.rate != 0 ? ", AAC " + std::to_string(audio_.rate) + " Hz" : std::string()) + " to " + path);
        return Status::Ok;
    }

    platform::NativeSurface surface() const noexcept override { return {window_, nullptr}; }

    void frame(std::int64_t pts_ns, std::int64_t paused_ns, bool stamped) override {
        (void)pts_ns;
        frames_sent_.fetch_add(1, std::memory_order_relaxed);
        // without stamped images the surface stamps the queue time: the paused time comes off as the encoder's offset (API 29)
        if (!stamped && paused_ns != offset_ns_ && video_ != nullptr) {
            AMediaFormat* p = AMediaFormat_new();
            AMediaFormat_setInt64(p, "time-offset-us", -paused_ns / 1000);
            (void)media_codec_26().set_parameters(video_, p);
            AMediaFormat_delete(p);
            offset_ns_ = paused_ns;
        }
    }

    void audio(std::span<const float> samples, std::uint32_t rate, std::uint32_t channels, std::int64_t pts_ns) override {
        if (audio_codec_ == nullptr || rate != audio_.rate || channels == 0) return;
        const std::uint32_t out_channels = std::min(channels, 2u);
        std::lock_guard lock(pcm_mutex_);
        if (pcm_.empty()) { pcm_pts_ns_ = pts_ns; pcm_frames_ = 0; }
        for (std::size_t i = 0; i + channels <= samples.size(); i += channels)
            for (std::uint32_t c = 0; c < out_channels; ++c) {
                const float v = std::clamp(samples[i + c], -1.0f, 1.0f);
                pcm_.push_back(static_cast<std::int16_t>(v * 32767.0f));
            }
    }

    Status poll(std::string& error) override {
        if (!failed_.load(std::memory_order_acquire)) return Status::Ok;
        std::lock_guard lock(mutex_);
        error = error_;
        return Status::EncoderError;
    }

    Status finish(std::string& error) override {
        if (!started_codecs_) return Status::Ok;
        // the frames already queued on the surface reach the encoder before its end of stream
        const std::int64_t until = platform::monotonic_ns() + kFinishWaitNs / 6;
        while (video_samples_.load() < frames_sent_.load() && !failed_.load() && platform::monotonic_ns() < until) platform::sleep_ns(5'000'000);
        eos_requested_.store(true, std::memory_order_release);
        if (media_codec_26().signal_end_of_input_stream(video_) != AMEDIA_OK) video_eos_.store(true);
        const std::int64_t end = platform::monotonic_ns() + kFinishWaitNs;
        while ((!video_eos_.load() || (audio_codec_ != nullptr && !audio_eos_.load())) && !failed_.load() && platform::monotonic_ns() < end) platform::sleep_ns(5'000'000);
        const bool complete = video_eos_.load() && (audio_codec_ == nullptr || audio_eos_.load());
        running_.store(false);
        if (thread_.joinable) platform::join_thread(thread_);
        Status s = Status::Ok;
        {
            std::lock_guard lock(mutex_);
            if (muxer_started_) {
                if (AMediaMuxer_stop(muxer_) != AMEDIA_OK) { error = "MediaMuxer did not finish the file"; s = Status::FileError; }
                muxer_started_ = false;
            } else {
                error = "the encoder gave no output: the file holds no frame";
                s = Status::EncoderError;
            }
            if (failed_.load() && s == Status::Ok) { error = error_; s = Status::EncoderError; }
        }
        if (s == Status::Ok && !complete) core::emit(core::Severity::Warning, "player", "the encoder's end of stream did not arrive in time: the file ends at the last frame written");
        core::emit(core::Severity::Info, "player", "recording finished: " + std::to_string(video_samples_.load()) + " video samples of " + std::to_string(frames_sent_.load()) + " frames sent, " +
                                                    std::to_string(audio_samples_.load()) + " audio samples");
        if (muxer_ != nullptr) { AMediaMuxer_delete(muxer_); muxer_ = nullptr; }
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
        stop_codecs();
        return s;
    }

private:
    static void drain_main(void* self) {
        platform::set_current_thread_name("jage-encoder");
        static_cast<MediaEncoder*>(self)->drain_loop();
    }

    void drain_loop() {
        while (running_.load(std::memory_order_acquire) && !failed_.load()) {
            feed_audio();
            const bool video = drain(video_, 0, audio_codec_ != nullptr ? 5'000 : 10'000);
            const bool audio = audio_codec_ != nullptr && drain(audio_codec_, 1, 0);
            if (!video && !audio && video_eos_.load() && (audio_codec_ == nullptr || audio_eos_.load())) platform::sleep_ns(2'000'000);
        }
    }

    void feed_audio() {
        if (audio_codec_ == nullptr || audio_eos_queued_) return;
        const bool eos = eos_requested_.load(std::memory_order_acquire);
        for (;;) {
            std::size_t available = 0;
            {
                std::lock_guard lock(pcm_mutex_);
                available = pcm_.size();
            }
            if (available == 0 && !eos) return;
            const ssize_t idx = AMediaCodec_dequeueInputBuffer(audio_codec_, eos ? 10'000 : 0);
            if (idx < 0) return;
            std::size_t capacity = 0;
            std::uint8_t* buf = AMediaCodec_getInputBuffer(audio_codec_, static_cast<std::size_t>(idx), &capacity);
            std::size_t bytes = 0;
            std::int64_t pts = 0;
            {
                std::lock_guard lock(pcm_mutex_);
                const std::size_t n = std::min(pcm_.size(), capacity / sizeof(std::int16_t));
                for (std::size_t i = 0; i < n; ++i) std::memcpy(buf + i * sizeof(std::int16_t), &pcm_[i], sizeof(std::int16_t));
                pcm_.erase(pcm_.begin(), pcm_.begin() + static_cast<std::ptrdiff_t>(n));
                bytes = n * sizeof(std::int16_t);
                pts = pcm_pts_ns_ + sample_time_ns(pcm_frames_, audio_.rate);
                const std::uint32_t ch = std::min(audio_.channels, 2u);
                pcm_frames_ += n / ch;
            }
            const bool last = eos && bytes == 0;
            const std::uint32_t flags = last ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM : 0;
            (void)AMediaCodec_queueInputBuffer(audio_codec_, static_cast<std::size_t>(idx), 0, bytes, static_cast<std::uint64_t>((base_ns_ + pts) / 1000), flags);
            if (last) { audio_eos_queued_ = true; return; }
        }
    }

    // One output of `codec` into the muxer; true when it gave one.
    bool drain(AMediaCodec* codec, int track, std::int64_t timeout_us) {
        AMediaCodecBufferInfo info{};
        const ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, timeout_us);
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* f = AMediaCodec_getOutputFormat(codec);
            std::lock_guard lock(mutex_);
            const ssize_t t = AMediaMuxer_addTrack(muxer_, f);
            AMediaFormat_delete(f);
            if (t < 0) return fail("MediaMuxer refused the " + std::string(track == 0 ? "video" : "audio") + " track");
            (track == 0 ? video_track_ : audio_track_) = t;
            if (video_track_ >= 0 && (audio_codec_ == nullptr || audio_track_ >= 0)) {
                // every track is known: the muxer starts and takes what waited
                if (AMediaMuxer_start(muxer_) != AMEDIA_OK) return fail("MediaMuxer did not start");
                muxer_started_ = true;
                for (Sample& s : pending_) (void)write_locked(s.track, s.data.data(), s.info);
                pending_.clear();
            }
            return true;
        }
        if (idx < 0) return false;
        std::size_t size = 0;
        std::uint8_t* data = AMediaCodec_getOutputBuffer(codec, static_cast<std::size_t>(idx), &size);
        const bool config = (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0;
        if (!config && info.size > 0 && data != nullptr) {
            std::lock_guard lock(mutex_);
            if (muxer_started_) {
                (void)write_locked(track, data, info);
            } else {
                Sample s;
                s.track = track;
                s.data.assign(data + info.offset, data + info.offset + info.size);
                s.info = info;
                s.info.offset = 0;
                pending_.push_back(std::move(s));
            }
        }
        if ((info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0) (track == 0 ? video_eos_ : audio_eos_).store(true);
        (void)AMediaCodec_releaseOutputBuffer(codec, static_cast<std::size_t>(idx), false);
        return true;
    }

    bool write_locked(int track, const std::uint8_t* data, const AMediaCodecBufferInfo& info) {
        const ssize_t t = track == 0 ? video_track_ : audio_track_;
        AMediaCodecBufferInfo i = info;
        i.flags &= kBufferKeyFrame;
        if (AMediaMuxer_writeSampleData(muxer_, static_cast<std::size_t>(t), data, &i) != AMEDIA_OK) return fail("MediaMuxer did not write a sample");
        (track == 0 ? video_samples_ : audio_samples_).fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool fail(const std::string& what) {
        if (!failed_.exchange(true)) {
            error_ = what;
            core::emit(core::Severity::Error, "player", "recording: " + what);
        }
        return false;
    }

    void stop_codecs() {
        if (started_codecs_) {
            if (video_ != nullptr) (void)AMediaCodec_stop(video_);
            if (audio_codec_ != nullptr) (void)AMediaCodec_stop(audio_codec_);
            started_codecs_ = false;
        }
    }

    void close() {
        running_.store(false);
        if (thread_.joinable) platform::join_thread(thread_);
        stop_codecs();
        if (muxer_ != nullptr) {
            if (muxer_started_) (void)AMediaMuxer_stop(muxer_);
            AMediaMuxer_delete(muxer_);
            muxer_ = nullptr;
            muxer_started_ = false;
        }
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
        if (video_ != nullptr) { AMediaCodec_delete(video_); video_ = nullptr; }
        if (audio_codec_ != nullptr) { AMediaCodec_delete(audio_codec_); audio_codec_ = nullptr; }
        if (window_ != nullptr) { ANativeWindow_release(window_); window_ = nullptr; }
    }

    AMediaCodec* video_ = nullptr;
    AMediaCodec* audio_codec_ = nullptr;
    AMediaMuxer* muxer_ = nullptr;
    ANativeWindow* window_ = nullptr;
    int fd_ = -1;
    AudioFormat audio_;
    std::int64_t base_ns_ = 0, offset_ns_ = 0;
    bool started_codecs_ = false;
    platform::ThreadHandle thread_;
    std::atomic<bool> running_{false}, failed_{false}, eos_requested_{false}, video_eos_{false}, audio_eos_{false};
    bool audio_eos_queued_ = false;  // the drain thread's
    std::atomic<std::uint64_t> frames_sent_{0}, video_samples_{0}, audio_samples_{0};
    std::mutex mutex_;  // the muxer, its tracks, the samples before its start, the error
    bool muxer_started_ = false;
    ssize_t video_track_ = -1, audio_track_ = -1;
    std::vector<Sample> pending_;
    std::string error_;
    std::mutex pcm_mutex_;
    std::deque<std::int16_t> pcm_;
    std::int64_t pcm_pts_ns_ = 0;   // the stamp of the first sample frame since the queue last ran dry
    std::uint64_t pcm_frames_ = 0;  // sample frames queued since then
};

}  // namespace

std::unique_ptr<Encoder> create_platform_encoder() {
    return guard_android_encoder_api(android_get_device_api_level(), std::make_unique<MediaEncoder>());
}

}  // namespace jage::player::capture
