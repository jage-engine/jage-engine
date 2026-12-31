#include "jage/video/video.hpp"
#include <algorithm>
#include <cmath>
#include "jage/core/saturate.hpp"
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::video {
using namespace jage;
struct Player::Worker {
    Factory create;
    std::string path;
    bool loop;
    platform::ThreadHandle thread;
    std::mutex lock;
    std::condition_variable changed;
    std::deque<Frame> frames;
    std::vector<std::uint8_t> spare;
    Info info;
    audio::ClipRef clip;
    std::string error;
    std::atomic<bool> quit{false};
    bool ended = false;  // no picture is left from the last seek to the track's end
    double jump = -1;
    std::uint32_t seek_pictures = 0;
    double seek_cpu_ms = 0;
    Worker(Factory f, std::string file, bool repeat) : create(f), path(std::move(file)), loop(repeat) {}
    ~Worker() {
        { std::lock_guard guard(lock); quit = true; }
        changed.notify_one();
        if (thread.joinable) platform::join_thread(thread);
    }
    static void run(void* self) {
        auto& w = *static_cast<Worker*>(self);
        platform::set_current_thread_name("jage-video");
        std::string why;
        if (!w.decode(why)) {
            std::lock_guard guard(w.lock);
            w.error = why.empty() ? "invalid video track" : std::move(why);
        }
    }
    bool unpack(platform::ScopedTempDir& stage) {
        const auto file = stage.child("movie.mp4");
        platform::MappedFile source;
        platform::AppendFile copy;
        if (!source.open(path) || !stage.create() || !copy.create_new(file)) return false;
        for (auto rest = source.bytes(); !rest.empty() && !quit;) {
            const auto part = rest.first(std::min(rest.size(), std::size_t{4} << 20));
            if (!copy.write({reinterpret_cast<const char*>(part.data()), part.size()})) return false;
            rest = rest.subspan(part.size());
        }
        path = file;
        return true;
    }
    // The 16 bit clip in parts, so a stop does not wait for a long one.
    audio::ClipRef make_sound(const assets::AudioClip& sound, double seconds, std::string& why) {
        assets::AudioBlob blob;
        blob.sample_rate = sound.sample_rate;
        blob.channels = sound.channels;
        blob.frames = core::saturate_cast<std::uint32_t>(std::round(seconds * sound.sample_rate));
        blob.bytes.resize(std::size_t{blob.frames} * blob.channels * 2);
        const std::size_t count = std::min(sound.samples.size(), std::size_t{blob.frames} * blob.channels);
        for (std::size_t i = 0; i < count; ++i) {
            if (i % 65536 == 0 && quit) return {};
            const auto value = core::saturate_cast<std::int16_t>(std::round(std::clamp(sound.samples[i], -1.0f, 1.0f) * 32767.0f));
            std::memcpy(blob.bytes.data() + i * 2, &value, 2);
        }
        return audio::make_clip(std::move(blob), "video", why);
    }
    bool decode(std::string& why) {
        platform::ScopedTempDir stage("movie", false);
        if (!platform::read_only_root(path).empty() && !unpack(stage)) {
            why = "cannot read packaged movie";
            return false;
        }
        if (quit) return true;
        auto decoder = create ? create() : nullptr;
        assets::AudioClip sound;
        Info track;
        if (!decoder) return false;
        decoder->watch(quit);
        // the system's decoder opens the file itself
        if (platform::detail::refused_path(path, platform::detail::FileUse::Read)) { why = platform::detail::outside_text(path); return false; }
        if (!decoder->open(path, track, sound, why) || !track.valid()) return false;
        audio::ClipRef pcm;
        if (track.sound) {
            if (sound.samples.empty() || sound.sample_rate < 8000 || sound.sample_rate > 96000 || sound.channels < 1 || sound.channels > 2) return false;
            pcm = make_sound(sound, track.duration, why);
            if (!pcm) return false;
            sound = {};
        }
        { std::lock_guard guard(lock); info = track; clip = std::move(pcm); }
        const std::size_t size = static_cast<std::size_t>(track.width) * track.height * 4;
        const std::size_t capacity = std::clamp((64u << 20) / size, std::size_t{2}, std::size_t{8});
        double epoch = 0, target = 0;
        bool end = false, produced = false;
        std::uint32_t pictures = 0;
        auto cpu = platform::thread_cpu_ns();
        Frame frame;
        for (;;) {
            double at = -1;
            {
                std::unique_lock guard(lock);
                changed.wait(guard, [&] { return quit || jump >= 0 || (!end && frames.size() < capacity); });
                if (quit) return true;
                if (frame.rgba.empty()) frame.rgba.swap(spare);
                at = jump;
                jump = -1;
            }
            if (at >= 0) {
                epoch = 0;
                target = at;
                end = produced = false;
                pictures = 0;
                cpu = platform::thread_cpu_ns();
                if (at < track.duration && !decoder->seek(at, why)) return false;
            }
            JAGE_PROFILE_ZONE("video.decode", "video");
            if (target >= track.duration || !decoder->read(frame, why)) {
                // the sound may outlast the pictures: only a whole pass without one is no video track
                if (!why.empty() || (!produced && target <= 0)) return false;
                if (!loop) {
                    end = true;
                    std::lock_guard guard(lock);
                    ended = jump < 0;
                    continue;
                }
                if (!decoder->seek(0, why)) return false;
                epoch += track.duration;
                target = 0;
                produced = false;
                continue;
            }
            ++pictures;
            if (!std::isfinite(frame.pts) || frame.rgba.size() != size) return false;
            if (frame.pts + 0.999 / track.fps < target || frame.pts >= track.duration) continue;
            frame.wrap = !produced && epoch > 0;
            frame.pts += epoch;
            std::lock_guard guard(lock);
            if (jump >= 0) continue;
            if (!produced && epoch <= 0) {
                seek_pictures = pictures;
                seek_cpu_ms = static_cast<double>(platform::thread_cpu_ns() - cpu) * 1e-6;
            }
            frames.push_back(std::move(frame));
            frame = {};
            produced = true;
        }
    }
};

Player::Player(audio::Engine& mixer, Factory create) : mixer_(mixer), create_(create) {}
Player::~Player() { stop(); }
void Player::stop() {
    if (voice_.valid()) mixer_.stop(voice_);
    voice_ = {};
    worker_.reset();
    started_ = false;
    stats_.finished = true;
}
bool Player::play(std::string path, Options options) {
    stop();
    stats_ = {};
    info_ = {};
    start_ = 0;
    error_.clear();
    options_ = std::move(options);
    volume(options_.volume);
    worker_ = std::make_unique<Worker>(create_, std::move(path), options_.loop);
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, 4u << 20, Worker::run, worker_.get(), worker_->thread)) {
        error_ = "could not start video worker";
        stop();
        return false;
    }
    return true;
}
bool Player::seek(double seconds) {
    if (!worker_ || !std::isfinite(seconds) || info_.duration <= 0 || !error_.empty()) return false;
    seconds = std::clamp(seconds, 0.0, info_.duration);
    if (options_.loop && seconds >= info_.duration) seconds = 0;
    if (voice_.valid()) mixer_.stop(voice_);
    voice_ = {};
    started_ = false;
    start_ = seconds;
    stats_ = {};
    stats_.clock = seconds;
    std::lock_guard guard(worker_->lock);
    worker_->jump = seconds;
    worker_->ended = false;
    worker_->frames.clear();
    worker_->changed.notify_one();
    return true;
}
void Player::volume(float gain) {
    options_.volume = std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) : 0;
    if (voice_.valid()) mixer_.set_volume_scale(voice_, options_.volume);
}
bool Player::update(double dt, Frame& frame) {
    if (!worker_ || stats_.finished) return false;
    std::unique_lock guard(worker_->lock);
    if (!worker_->error.empty()) {
        error_ = worker_->error;
        guard.unlock();
        stop();
        return false;
    }
    info_ = worker_->info;
    stats_.seek_pictures = worker_->seek_pictures;
    stats_.seek_cpu_ms = worker_->seek_cpu_ms;
    auto& q = worker_->frames;
    if (!started_) {
        if (q.empty() && !worker_->ended) return false;
        if (worker_->clip && mixer_.opening()) return false;
        period_ = 0;
        if (worker_->clip && mixer_.running()) {
            const auto device = mixer_.device_info();
            if (device.rate) period_ = static_cast<double>(device.period_frames) / device.rate;
            audio::PlaybackParams params;
            params.spatial = audio::SpatialMode::TwoD;
            params.reverb_send = 0;
            params.priority = 0;
            params.loop = options_.loop;
            params.bus = options_.bus;
            audio::PlayOptions play;
            play.volume_scale = options_.volume;
            play.start_time = start_;
            voice_ = mixer_.play(worker_->clip, params, play);
            if (!voice_.valid()) {
                error_ = "video mixer voice refused";
                guard.unlock();
                stop();
                return false;
            }
        }
        started_ = true;
    } else if (voice_.valid()) {
        const auto voice = mixer_.voice(voice_);
        if (!voice.active) {
            stats_.clock = info_.duration;
            stats_.finished = true;
            if (options_.loop) error_ = "video voice stopped";
        } else if (!mixer_.silenced()) {
            const double previous = stats_.clock + static_cast<double>(stats_.loops) * info_.duration;
            const double next = std::max(previous, mixer_.audible_seconds(voice_));
            if (options_.loop) stats_.loops = static_cast<std::uint64_t>(next / info_.duration);
            stats_.clock = next - static_cast<double>(stats_.loops) * info_.duration;
        }
    } else if (dt > 0 && std::isfinite(dt) && !mixer_.silenced()) {
        stats_.clock += std::min(dt, info_.duration);
        if (stats_.clock >= info_.duration) {
            if (options_.loop) { stats_.clock -= info_.duration; ++stats_.loops; }
            else { stats_.clock = info_.duration; stats_.finished = true; }
        }
    }
    const double now = stats_.clock + static_cast<double>(stats_.loops) * info_.duration;
    // Reserve one mixer period at the seam for the output clock's callback granularity.
    const auto due = [&](const Frame& f) {
        const double reserve = f.wrap ? std::min(period_, 0.25 / info_.fps) : 0;
        return f.pts <= now + 0.5 / info_.fps + reserve;
    };
    core::counter("video.queue", "video", static_cast<std::int64_t>(q.size()));
    if (q.empty() || !due(q.front())) return false;
    while (q.size() > 1 && due(q[1])) { q.pop_front(); ++stats_.dropped; }
    if (worker_->spare.empty()) frame.rgba.swap(worker_->spare);
    frame = std::move(q.front());
    q.pop_front();
    guard.unlock();
    worker_->changed.notify_one();
    ++stats_.displayed;
    stats_.offset_ms = (frame.pts - now) * 1000;
    core::counter("video.dropped", "video", static_cast<std::int64_t>(stats_.dropped));
    core::counter("video.offset_us", "video", core::saturate_cast<std::int64_t>(std::round(stats_.offset_ms * 1000)));
    return true;
}
}  // namespace jage::video
