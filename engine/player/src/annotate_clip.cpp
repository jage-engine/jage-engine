#include "annotate_clip.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <string_view>
#include <utility>

#include "jage/assets/image.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::player::annotate {

struct ClipFrames {
    struct Frame {
        std::int64_t ns;
        std::shared_ptr<const std::vector<std::uint8_t>> jpeg;
    };
    std::deque<Frame> samples;
    std::uint32_t width = 0, height = 0;
    std::size_t bytes = 0;
    std::int64_t end = 0;
};

namespace {
constexpr std::int64_t kPeriod = 200'000'000;
constexpr std::size_t kMaxBytes = 64u << 20;

// A single chunk of independent JPEG images. Movie and media use milliseconds.
struct Boxes {
    std::vector<std::uint8_t> data;
    void put(std::size_t pos, std::uint32_t n) {
        for (unsigned i = 0; i < 4; ++i) data[pos + i] = static_cast<std::uint8_t>(n >> (24 - 8 * i));
    }
    void word(std::uint32_t n) { data.resize(data.size() + 4); put(data.size() - 4, n); }
    void half(std::uint32_t n) {
        data.push_back(static_cast<std::uint8_t>(n >> 8));
        data.push_back(static_cast<std::uint8_t>(n));
    }
    void zeros(std::size_t n) { data.resize(data.size() + n); }
    void tag(std::string_view s) { for (char c : s) data.push_back(static_cast<std::uint8_t>(c)); }
    void matrix() {
        word(65536); zeros(12); word(65536); zeros(12); word(1u << 30);
    }
    void box(std::string_view name, auto write) {
        const auto start = data.size();
        word(0);
        tag(name);
        write();
        put(start, static_cast<std::uint32_t>(data.size() - start));
    }
};
}  // namespace

std::vector<std::uint8_t> clip_movie(const ClipFrames& clip) {
    if (clip.samples.empty()) return {};
    JAGE_PROFILE_ZONE("annotate.clip.pack", "annotate");
    Boxes b;
    b.data.reserve(clip.bytes + 2048);
    b.box("ftyp", [&] { b.tag("isom"); b.word(512); b.tag("isomiso2mp41"); });
    const auto offset = static_cast<std::uint32_t>(b.data.size() + 8);
    const auto count = static_cast<std::uint32_t>(clip.samples.size());
    b.box("mdat", [&] {
        for (const auto& frame : clip.samples) b.data.insert(b.data.end(), frame.jpeg->begin(), frame.jpeg->end());
    });
    const auto ms = [&](std::int64_t ns) { return static_cast<std::uint32_t>((ns - clip.samples.front().ns) / 1'000'000); };
    const auto duration = ms(clip.end);
    const auto sample_table = [&] {
        b.box("stsd", [&] {
            b.word(0); b.word(1);
            b.box("jpeg", [&] {
                b.zeros(6); b.half(1); b.zeros(16);
                b.half(clip.width); b.half(clip.height);
                b.word(72u << 16); b.word(72u << 16); b.word(0);
                b.half(1); b.zeros(32); b.half(24); b.half(65535);
            });
        });
        b.box("stts", [&] {
            b.word(0); b.word(count);
            for (std::size_t i = 0; i < count; ++i) {
                b.word(1);
                b.word((i + 1 == count ? duration : ms(clip.samples[i + 1].ns)) - ms(clip.samples[i].ns));
            }
        });
        b.box("stsc", [&] { b.word(0); b.word(1); b.word(1); b.word(count); b.word(1); });
        b.box("stsz", [&] {
            b.word(0); b.word(0); b.word(count);
            for (const auto& frame : clip.samples) b.word(static_cast<std::uint32_t>(frame.jpeg->size()));
        });
        b.box("stco", [&] { b.word(0); b.word(1); b.word(offset); });
    };
    b.box("moov", [&] {
        b.box("mvhd", [&] {
            b.zeros(12); b.word(1000); b.word(duration); b.word(65536); b.half(256);
            b.zeros(10); b.matrix(); b.zeros(24); b.word(2);
        });
        b.box("trak", [&] {
            b.box("tkhd", [&] {
                b.word(7); b.zeros(8); b.word(1); b.word(0); b.word(duration);
                b.zeros(16); b.matrix(); b.word(clip.width << 16); b.word(clip.height << 16);
            });
            b.box("mdia", [&] {
                b.box("mdhd", [&] { b.zeros(12); b.word(1000); b.word(duration); b.half(0x55c4); b.half(0); });
                b.box("hdlr", [&] { b.zeros(8); b.tag("vide"); b.zeros(13); });
                b.box("minf", [&] {
                    b.box("vmhd", [&] { b.word(1); b.zeros(8); });
                    b.box("dinf", [&] {
                        b.box("dref", [&] { b.word(0); b.word(1); b.box("url ", [&] { b.word(1); }); });
                    });
                    b.box("stbl", sample_table);
                });
            });
        });
    });
    return std::move(b.data);
}

struct ClipRing::State {
    std::mutex mutex;
    ClipFrames live;
    std::atomic<bool> busy{false};
    std::shared_ptr<std::atomic_size_t> retained = std::make_shared<std::atomic_size_t>(0);
    std::int64_t window = 0, reset = -1;
    std::uint32_t limit = 0, width = 0, height = 0;
    float scale = 0;

    void evict() {
        live.bytes -= live.samples.front().jpeg->size();
        live.samples.pop_front();
    }

    void trim(std::int64_t now) {
        while (!live.samples.empty() && live.samples.front().ns < now - window) evict();
    }

};

void ClipRing::encode(std::int64_t stamp, std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& pixels) const {
    JAGE_PROFILE_ZONE("annotate.clip.jpeg", "annotate");
    const auto side = std::max(w, h);
    if (!w || !h || pixels.size() != std::size_t{4} * w * h) return;
    assets::Image image;
    const auto limit = state_->limit;
    const auto size = [&](std::uint32_t n) { return side <= limit ? n : std::max(1u, (n * limit + side / 2) / side); };
    image.width = size(w);
    image.height = size(h);
    image.format = assets::PixelFormat::RGBA8;
    image.pixels.resize(image.width * image.height * 4);
    for (std::uint32_t y = 0; y < image.height; ++y) {
        const std::size_t row = static_cast<std::size_t>(y * h / image.height) * w;
        for (std::uint32_t x = 0; x < image.width; ++x)
            std::memcpy(&image.pixels[4 * (y * image.width + x)], &pixels[4 * (row + x * w / image.width)], 4);
    }
    append(stamp, image.width, image.height, assets::encode_jpeg(image, 75));
}

void ClipRing::append(std::int64_t stamp, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> bytes) const {
    if (bytes.empty() || bytes.size() > kMaxBytes) return;
    auto& s = *state_;
    using Bytes = std::vector<std::uint8_t>;
    const std::size_t n = bytes.size();
    // Count each allocation once, including pictures still held by a closed draft.
    auto jpeg = std::shared_ptr<const Bytes>(new Bytes(bytes.begin(), bytes.end()), [budget = s.retained](const Bytes* data) {
        budget->fetch_sub(data->size());
        delete data;
    });
    s.retained->fetch_add(n);
    const std::lock_guard lock(s.mutex);
    if (stamp < s.reset || (!s.live.samples.empty() && stamp <= s.live.samples.back().ns)) return;
    s.trim(stamp);
    while (!s.live.samples.empty() && s.retained->load() > kMaxBytes) s.evict();
    if (s.retained->load() > kMaxBytes) return;
    s.live.width = width;
    s.live.height = height;
    s.live.bytes += n;
    s.live.samples.push_back({stamp, std::move(jpeg)});
}

ClipRing::ClipRing(std::uint32_t seconds, std::uint32_t width) : state_(std::make_shared<State>()) {
    state_->window = seconds * std::int64_t{1'000'000'000};
    state_->limit = width;
}

void ClipRing::pause(std::int64_t now) {
    if (paused_ < 0) paused_ = now;
}

void ClipRing::resume(std::int64_t now) {
    if (paused_ < 0) return;
    if (now > paused_) excluded_ += now - paused_;
    paused_ = -1;
}

std::int64_t ClipRing::time(std::int64_t now) const {
    return (paused_ < 0 ? now : paused_) - excluded_;
}

void ClipRing::extent(std::int64_t now, std::uint32_t width, std::uint32_t height, float scale) {
    auto& s = *state_;
    if (s.width == width && s.height == height && s.scale == scale) return;
    const std::lock_guard lock(s.mutex);
    s.width = width;
    s.height = height;
    s.scale = scale;
    s.reset = now;
    s.live = {};
    next_ = now;
}

bool ClipRing::due(std::int64_t now) const { return now >= next_ && !state_->busy.load() && jobs::started(); }

void ClipRing::sampled(std::int64_t now) {
    next_ = (now - next_ < kPeriod / 2 ? next_ : now) + kPeriod;
}

void ClipRing::submit(std::int64_t stamp, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> pixels) {
    if (!jobs::started() || state_->busy.exchange(true)) return;
    jobs::JobDesc job;
    job.name = "player.annotate-clip";
    job.subsystem = "player";
    job.background = true;
    job.fn = [ring = *this, stamp, width, height, rgba = std::move(pixels)] {
        ring.encode(stamp, width, height, rgba);
        ring.state_->busy.store(false);
    };
    jobs::run(std::move(job));
}

std::shared_ptr<const ClipFrames> ClipRing::snapshot(std::int64_t now) const {
    const std::lock_guard lock(state_->mutex);
    now = time(now);
    state_->trim(now);
    if (state_->live.samples.empty()) return {};
    auto result = std::make_shared<ClipFrames>(state_->live);
    result->end = std::max(now, result->samples.back().ns + 1'000'000);
    return result;
}

}  // namespace jage::player::annotate
