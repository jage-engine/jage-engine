#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

#include "director.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {

constexpr std::uint32_t kBlock = 256;
constexpr std::uint32_t kCapacity = 8 * kBlock;

struct Generator {
    std::shared_ptr<Stream> stream;
    AudioGenerator fill;
    std::uint32_t rate = 0;

    void produce(const std::atomic<bool>& quit) {
        Stream& s = *stream;
        const auto stopped = [&] { return s.closing.load(std::memory_order_acquire) || quit.load(std::memory_order_acquire); };
        auto at = s.written.load(std::memory_order_relaxed);
        while (at + kBlock <= s.read.load(std::memory_order_acquire) + kCapacity && !stopped()) {
            JAGE_PROFILE_ZONE("audio.generate", "audio");
            std::span<float> samples(s.ring.data() + at % kCapacity * s.channels, kBlock * s.channels);
            std::fill(samples.begin(), samples.end(), 0.0f);
            fill(samples, at, rate);
            if (stopped()) return;
            for (float& x : samples) x = std::isfinite(x) ? std::clamp(x, -1.0f, 1.0f) : 0.0f;
            at += kBlock;
            s.written.store(at, std::memory_order_release);
        }
    }
};

}  // namespace

struct GeneratorFeed {
    std::mutex mutex;
    std::vector<std::shared_ptr<Generator>> list;
    bool running = false;  // the thread is there; it ends with the last generator
    std::atomic<std::size_t> count{0};
    std::atomic<bool> quit{false};
};

namespace {

void feed_main(void* user) {
    auto* const held = static_cast<std::shared_ptr<GeneratorFeed>*>(user);
    const std::shared_ptr<GeneratorFeed> feed = std::move(*held);
    delete held;
    platform::set_current_thread_name("jage-audio-fill");
    if (!platform::set_current_thread_priority(platform::ThreadPriority::High))
        core::emit(core::Severity::Info, "audio", "the generator thread keeps its priority: the system refused High");
    std::vector<std::shared_ptr<Generator>> work, gone;
    for (;;) {
        {
            const std::lock_guard lock(feed->mutex);
            const bool quit = feed->quit.load(std::memory_order_acquire);
            std::erase_if(feed->list, [&](std::shared_ptr<Generator>& g) {
                if (!quit && !g->stream->closing.load(std::memory_order_acquire)) return false;
                gone.push_back(std::move(g));
                return true;
            });
            feed->count.store(feed->list.size(), std::memory_order_release);
            work = feed->list;
            if (work.empty()) feed->running = false;
        }
        gone.clear();  // a callback's own state goes without the lock
        if (work.empty()) return;
        for (const auto& g : work) g->produce(feed->quit);
        work.clear();
        platform::sleep_ns(4'000'000);
    }
}

}  // namespace

std::shared_ptr<GeneratorFeed> make_generator_feed() { return std::make_shared<GeneratorFeed>(); }

void stop_generators(GeneratorFeed& feed) noexcept { feed.quit.store(true, std::memory_order_release); }

std::size_t generators_running(const GeneratorFeed& feed) noexcept { return feed.count.load(std::memory_order_acquire); }

void Streamer::generate(const std::shared_ptr<Stream>& stream, std::uint32_t rate) {
    if (!stream->fill) return;
    auto g = std::make_shared<Generator>();
    g->stream = stream;
    g->fill = std::move(stream->fill);
    g->rate = rate;
    stream->fill = nullptr;
    const std::lock_guard lock(feed_->mutex);
    if (!feed_->running) {
        auto* const held = new std::shared_ptr<GeneratorFeed>(feed_);
        platform::ThreadHandle thread;
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, &feed_main, held, thread)) {
            delete held;
            stream->end.store(0, std::memory_order_release);
            stream->closing.store(true, std::memory_order_release);
            core::emit(core::Severity::Error, "audio", "the generator thread did not start: a procedural stream has no sound");
            return;
        }
        platform::detach_thread(thread);  // a stop waits for no callback
        feed_->running = true;
    }
    feed_->list.push_back(std::move(g));
    feed_->count.store(feed_->list.size(), std::memory_order_release);
}

void Stream::report_underrun() {
    if (warned || dry_spells.load(std::memory_order_relaxed) == 0) return;
    warned = true;
    core::emit(core::Severity::Warning, "audio", "procedural audio stream ran dry and faded to silence");
}

ClipRef generator_clip(std::shared_ptr<Stream> stream, std::uint32_t rate) {
    auto clip = std::make_shared<Clip>();
    clip->info = {"generator", ClipFormat::Float32, rate, stream->channels, UINT64_MAX};
    clip->live = std::move(stream);
    return clip;
}

VoiceHandle Engine::play_stream(AudioGenerator fill, std::uint32_t channels, std::string_view bus) {
    Impl& m = *impl_;
    if ((!m.running && m.beside == nullptr) || !fill || (channels != 1 && channels != 2)) return {};
    if (!bus.empty() && find_bus(bus) == UINT32_MAX) return {};
    const auto stream = std::make_shared<Stream>();
    stream->generated = true;
    stream->channels = channels;
    stream->capacity = kCapacity;
    stream->ring.resize(std::size_t{kCapacity} * channels);
    // the feed thread serves every caller: a generator runs under the marks of the call that plays it
    const auto carried = std::make_shared<platform::Carried<AudioGenerator>>(std::move(fill));
    stream->fill = [carried](std::span<float> samples, std::uint64_t first, std::uint32_t rate) { carried->run([&](AudioGenerator& f) { f(samples, first, rate); }); };
    PlaybackParams params;
    params.bus = bus;
    params.spatial = SpatialMode::TwoD;
    params.loop = true;
    params.reverb_send = 0;
    const VoiceHandle voice = play(generator_clip(stream, m.rate), params);
    if (!voice.valid() || !stream->closing.load(std::memory_order_acquire)) return voice;
    stop(voice);
    return {};
}

std::uint64_t Engine::stream_underruns(VoiceHandle voice) const noexcept {
    const Impl& m = *impl_;
    if (!voice.valid() || voice.index >= m.pool.size()) return 0;
    const auto& v = m.pool[voice.index];
    if (v.generation != voice.generation || !v.clip || !v.clip->live) return 0;
    return v.clip->live->dry_spells.load(std::memory_order_relaxed);
}

}  // namespace jage::audio
