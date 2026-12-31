// The recording's state machine (manual 26, "Photos and recordings"): frame slots on the frame clock, pause, the encoder's lifetime.
#include <algorithm>
#include <utility>

#include "jage/platform/confine.hpp"
#include "jage/player/capture.hpp"

namespace jage::player::capture {
namespace {

class AndroidApiGuardedEncoder final : public Encoder {
public:
    AndroidApiGuardedEncoder(int api_level, std::unique_ptr<Encoder> inner) : api_level_(api_level), inner_(std::move(inner)) {}

    Status open(const std::string& path, const RecordingDesc& desc, const AudioFormat& audio, std::int64_t clock_base_ns, RecordingDesc& taken, std::string& error) override {
        if (!android_encoder_supported(api_level_, error)) return Status::NoEncoder;
        if (!inner_) { error = "this platform has no video encoder"; return Status::NoEncoder; }
        return inner_->open(path, desc, audio, clock_base_ns, taken, error);
    }
    platform::NativeSurface surface() const noexcept override { return inner_ ? inner_->surface() : platform::NativeSurface{}; }
    void frame(std::int64_t pts_ns, std::int64_t paused_ns, bool stamped) override { if (inner_) inner_->frame(pts_ns, paused_ns, stamped); }
    void audio(std::span<const float> samples, std::uint32_t rate, std::uint32_t channels, std::int64_t pts_ns) override { if (inner_) inner_->audio(samples, rate, channels, pts_ns); }
    Status poll(std::string& error) override { return inner_ ? inner_->poll(error) : Status::NoEncoder; }
    Status finish(std::string& error) override { return inner_ ? inner_->finish(error) : Status::Ok; }

private:
    int api_level_ = 0;
    std::unique_ptr<Encoder> inner_;
};

}  // namespace

bool android_encoder_supported(int api_level, std::string& error) {
    if (api_level >= kAndroidEncoderMinApi) return true;
    error = "recording needs Android 8.0";
    return false;
}

std::string_view no_encoder_message_for(bool android, int api_level) noexcept {
    if (!android) return "this platform has no video encoder (Android's MediaCodec and macOS's VideoToolbox record; a photo works everywhere)";
    return api_level < kAndroidEncoderMinApi ? "recording needs Android 8.0" : std::string_view();
}

std::unique_ptr<Encoder> guard_android_encoder_api(int api_level, std::unique_ptr<Encoder> inner) {
    return std::make_unique<AndroidApiGuardedEncoder>(api_level, std::move(inner));
}

std::string_view status_name(Status s) noexcept {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::Busy: return "busy";
        case Status::Idle: return "idle";
        case Status::NoEncoder: return "no-encoder";
        case Status::BadRequest: return "bad-request";
        case Status::FileError: return "file-error";
        case Status::EncoderError: return "encoder-error";
        case Status::NoDevice: return "no-device";
    }
    return "unknown";
}

std::string_view state_name(State s) noexcept {
    switch (s) {
        case State::Idle: return "idle";
        case State::Recording: return "recording";
        case State::Paused: return "paused";
    }
    return "unknown";
}

bool valid(const RecordingDesc& d, std::string& error) {
    if (d.width < 128 || d.width > 4096 || d.height < 128 || d.height > 4096 || d.width % 2 != 0 || d.height % 2 != 0) {
        error = "the size " + std::to_string(d.width) + "x" + std::to_string(d.height) + " is not two even numbers from 128 to 4096";
        return false;
    }
    if (d.fps_den < 1 || d.fps_den > 1001 || d.fps < d.fps_den || d.fps > 120u * d.fps_den) {
        error = "the rate " + std::to_string(d.fps) + "/" + std::to_string(d.fps_den) + " is not 1 to 120 frames a second over a denominator of 1 to 1001";
        return false;
    }
    if (d.bitrate != 0 && (d.bitrate < 100'000 || d.bitrate > 200'000'000)) {
        error = "the bitrate " + std::to_string(d.bitrate) + " is not 100 kbit/s to 200 Mbit/s";
        return false;
    }
    return true;
}

std::uint32_t bitrate_for(const RecordingDesc& d) noexcept {
    if (d.bitrate != 0) return d.bitrate;
    const std::uint64_t bits = static_cast<std::uint64_t>(d.width) * d.height * d.fps / (10u * std::max(1u, d.fps_den));
    return static_cast<std::uint32_t>(std::clamp<std::uint64_t>(bits, 500'000, 50'000'000));
}

Recorder::~Recorder() {
    std::string error;
    (void)stop(error);
}

Status Recorder::start(std::unique_ptr<Encoder> encoder, const std::string& path, const RecordingDesc& desc, const AudioFormat& audio, std::int64_t now_ns, std::string& error) {
    if (state_ != State::Idle) { error = "a recording runs"; return Status::Busy; }
    if (!encoder) { error = "this platform has no video encoder"; return Status::NoEncoder; }
    if (!valid(desc, error)) return Status::BadRequest;
    const std::int64_t base = now_ns > 0 ? now_ns : 1;  // a zero base would read as no timestamp
    RecordingDesc taken = desc;
    if (desc.audio && (audio.rate == 0 || audio.channels == 0)) { error = "the recording asks for sound and the mixer's output is not there"; return Status::EncoderError; }
    retired_.reset();
    if (platform::detail::refused_path(path, platform::detail::FileUse::Write)) { error = platform::detail::outside_text(path); return Status::FileError; }  // the system's encoder opens it
    const Status s = encoder->open(path, desc, desc.audio ? audio : AudioFormat{}, base, taken, error);
    if (s != Status::Ok) return s;
    encoder_ = std::move(encoder);
    taken_ = taken;
    path_ = path;
    open_ns_ = base;
    start_ns_ = 0;
    started_ = false;
    resumed_ = false;
    epoch_ns_ = epoch_slot_ = 0;
    paused_since_ = 0;
    last_slot_ = -1;
    stats_ = {};
    state_ = State::Recording;
    return Status::Ok;
}

std::int64_t slot_time_ns(std::uint64_t m, std::uint32_t fps, std::uint32_t den) noexcept {
    if (fps == 0) return 0;
    const std::uint64_t d = static_cast<std::uint64_t>(den) * 1'000'000'000u;
    return static_cast<std::int64_t>((m / fps) * d + ((m % fps) * d) / fps);
}

std::uint64_t slot_at(std::int64_t t_ns, std::uint32_t fps, std::uint32_t den) noexcept {
    // the largest m with floor(m d / fps) <= t, that is m d < (t + 1) fps: a frame on the slot grid of the same rate is never early
    if (fps == 0 || den == 0 || t_ns < 0) return 0;
    const std::uint64_t d = static_cast<std::uint64_t>(den) * 1'000'000'000u, x = static_cast<std::uint64_t>(t_ns) + 1u;
    const std::uint64_t whole = (x / d) * fps, rest = (x % d) * fps;
    return rest == 0 ? whole - 1 : whole + (rest - 1) / d;
}

bool Recorder::frame_due(std::int64_t now_ns, std::int64_t& pts_ns) {
    if (state_ != State::Recording) return false;
    if (!started_) {
        start_ns_ = epoch_ns_ = std::max<std::int64_t>(now_ns, open_ns_);
        epoch_slot_ = 0;
        started_ = true;
    } else if (resumed_) {
        epoch_ns_ = now_ns;
        epoch_slot_ = last_slot_ + 1;
    }
    resumed_ = false;
    const std::int64_t t = std::max<std::int64_t>(0, now_ns - epoch_ns_);
    const auto slot = epoch_slot_ + static_cast<std::int64_t>(slot_at(t, taken_.fps, taken_.fps_den));
    if (slot <= last_slot_) return false;
    stats_.missed += static_cast<std::uint64_t>(slot - last_slot_ - 1);
    last_slot_ = slot;
    pts_ns = slot_time_ns(static_cast<std::uint64_t>(slot), taken_.fps, taken_.fps_den);
    return true;
}

void Recorder::frame_sent(std::int64_t pts_ns, bool stamped) {
    if (state_ != State::Recording || !encoder_) return;
    encoder_->frame(pts_ns, stats_.paused_ns, stamped);
    ++stats_.frames;
    stats_.last_pts_ns = pts_ns;
}

void Recorder::slot_dropped() noexcept {
    if (state_ == State::Recording) ++stats_.missed;
}
void Recorder::pause(std::int64_t now_ns) {
    if (state_ != State::Recording) return;
    state_ = State::Paused;
    paused_since_ = now_ns;
}

void Recorder::resume(std::int64_t now_ns) {
    if (state_ != State::Paused) return;
    if (started_) {
        stats_.paused_ns += std::max<std::int64_t>(0, now_ns - paused_since_);
        resumed_ = true;
    }
    state_ = State::Recording;
}

std::int64_t sample_time_ns(std::uint64_t samples, std::uint32_t rate) noexcept {
    if (rate == 0) return 0;
    return static_cast<std::int64_t>((samples / rate) * 1'000'000'000u + ((samples % rate) * 1'000'000'000u) / rate);
}

void Recorder::audio(std::span<const float> samples, std::uint32_t rate, std::uint32_t channels) {
    if (state_ != State::Recording || !encoder_ || !taken_.audio || rate == 0 || channels == 0 || !started_) return;
    const std::int64_t pts = start_ns_ - open_ns_ + sample_time_ns(stats_.audio_samples, rate);
    encoder_->audio(samples, rate, channels, pts);
    stats_.audio_samples += samples.size() / channels;
}

Status Recorder::poll(std::string& error) {
    if (state_ == State::Idle || !encoder_) return Status::Ok;
    const Status s = encoder_->poll(error);
    if (s == Status::Ok) return s;
    std::string ignored;
    (void)encoder_->finish(ignored);
    retired_ = std::move(encoder_);
    state_ = State::Idle;
    return s;
}

std::unique_ptr<Encoder> Recorder::end() {
    if (state_ == State::Idle || !encoder_) return nullptr;
    if (state_ == State::Paused) resume(paused_since_);
    state_ = State::Idle;
    return std::move(encoder_);
}

Status Recorder::stop(std::string& error) {
    if (state_ == State::Idle || !encoder_) { error = "no recording runs"; return Status::Idle; }
    if (state_ == State::Paused) resume(paused_since_);
    const Status s = encoder_->finish(error);
    retired_ = std::move(encoder_);
    state_ = State::Idle;
    return s;
}

}  // namespace jage::player::capture
