// Speaker layouts, beds, object audio and head tracking (manual chapter 30): each against channel gains computed here.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/head.hpp"
#include "jage/audio/layout.hpp"
#include "jage/audio/objects.hpp"
#include "jage/core/apple_system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "director.hpp"
#include "internal.hpp"

namespace a = jage::audio;
namespace p = jage::platform;

namespace {
constexpr double kMinus3dB = 0.70710678118654752, kPi = 3.14159265358979323846;
using Labels = std::vector<std::string_view>;

Labels labels(std::uint32_t channels) {
    switch (channels) {
        case 1: return {"FC"};
        case 2: return {"FL", "FR"};
        case 3: return {"FL", "FR", "FC"};
        case 4: return {"FL", "FR", "BL", "BR"};
        case 5: return {"FL", "FR", "FC", "BL", "BR"};
        case 6: return {"FL", "FR", "FC", "LFE", "SL", "SR"};
        case 7: return {"FL", "FR", "FC", "LFE", "BC", "SL", "SR"};
        default: return {"FL", "FR", "FC", "LFE", "BL", "BR", "SL", "SR"};
    }
}

// The rule of the manual's table, written apart from the engine's: what the speaker `from` adds to the speaker `at` of a layout.
double share(const Labels& to, std::string_view from, std::string_view at) {
    const auto has = [&](std::string_view s) { return std::find(to.begin(), to.end(), s) != to.end(); };
    if (!has("FL")) return at == to.front() ? 0.5 * (share(labels(2), from, "FL") + share(labels(2), from, "FR")) : 0;
    if (has(from)) return from == at ? 1 : 0;
    if (from == "LFE") return 0;
    if (from == "FC") return at == "FL" || at == "FR" ? kMinus3dB : 0;
    const std::string_view other = from == "BL" ? "SL" : from == "BR" ? "SR" : from == "SL" ? "BL" : "BR";
    if (has(other)) return at == other ? 1 : 0;
    return at == (from == "BL" || from == "SL" ? "FL" : "FR") ? kMinus3dB : 0;
}

// What a 5.1 and a 7.1 file's channels are scaled by on stereo, and the most the limiter may take from one at full scale, in dB.
constexpr double kBedOnStereo[2] = {1, 1}, kLimiterTakes[2] = {7.9, 10.2};

float level_of(std::size_t channel) { return 0.01f * static_cast<float>(channel + 1); }

std::vector<double> expected(const Labels& from, const Labels& to, std::size_t channels) {
    std::vector<double> out(channels, 0.0);
    for (std::size_t o = 0; o < std::min(channels, to.size()); ++o)
        for (std::size_t c = 0; c < from.size(); ++c) out[o] += static_cast<double>(level_of(c)) * share(to, from[c], to[o]);
    return out;
}

// every channel at a constant level of its own
jage::assets::AudioClip levels(std::uint32_t channels, std::size_t frames) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = static_cast<std::uint16_t>(channels);
    c.samples.resize(frames * channels);
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = level_of(i % channels);
    return c;
}

a::ClipRef clip_of(const jage::assets::AudioClip& pcm) {
    std::string error;
    a::ClipRef clip = a::make_clip(pcm, a::ClipFormat::Float32, "levels", error);
    if (clip == nullptr) std::printf("    no clip: %s\n", error.c_str());
    JAGE_CHECK(clip != nullptr);
    return clip;
}

a::ClipRef constant(float value) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.assign(48000, value);
    return clip_of(c);
}

a::Engine& started(a::EngineDesc d, bool default_device = false) {
    a::Engine& e = a::engine();
    if (e.running()) e.stop();
    if (d.device.empty() && !default_device) d.device = "offline";
    std::string error;
    const bool ok = e.start(d, error);
    if (!ok) std::printf("    the engine did not start: %s\n", error.c_str());
    JAGE_CHECK(ok);
    e.reset();
    e.set_listener(a::Listener{}, true);
    return e;
}
a::Engine& started(std::uint32_t channels = 0) {
    a::EngineDesc d;
    d.channels = channels;
    return started(d);
}

a::PlaybackParams looped(a::SpatialMode spatial) {
    a::PlaybackParams params;
    params.spatial = spatial;
    params.loop = true;
    params.reverb_send = 0;
    params.occludable = false;
    return params;
}

// the mixer's output from now on
struct Tap {
    a::Engine& e;
    std::uint32_t channels = 0;
    std::vector<float> samples;
    explicit Tap(a::Engine& engine) : e(engine) {
        std::uint32_t rate = 0;
        std::string error;
        JAGE_CHECK(e.start_tap([this](std::span<const float> s) { samples.insert(samples.end(), s.begin(), s.end()); }, rate, channels, error));
    }
    ~Tap() { e.stop_tap(); }
    Tap(const Tap&) = delete;
    Tap& operator=(const Tap&) = delete;
    [[nodiscard]] std::size_t frames() const { return channels == 0 ? 0 : samples.size() / channels; }
    [[nodiscard]] float at(std::size_t frame, std::size_t channel) const { return samples[frame * channels + channel]; }
    [[nodiscard]] std::vector<float> last() const { return samples.size() < channels ? std::vector<float>(channels, 0.0f) : std::vector<float>(samples.end() - static_cast<std::ptrdiff_t>(channels), samples.end()); }
};

bool matches(const std::vector<float>& got, const std::vector<double>& want, double tolerance, const char* what) {
    bool ok = got.size() == want.size();
    for (std::size_t i = 0; i < want.size() && ok; ++i) ok = std::fabs(static_cast<double>(got[i]) - want[i]) <= tolerance;
    if (ok) return true;
    std::printf("    %s: channel gains got", what);
    for (const float v : got) std::printf(" %.5f", static_cast<double>(v));
    std::printf(", computed");
    for (const double v : want) std::printf(" %.5f", v);
    std::printf("\n");
    return false;
}

// A pulled device whose callback may get another channel count than info() names. It keeps its last block and counts the callback's allocations.
struct OddFormat { std::uint32_t channels = 2, speakers = 0, delivered = 0; };
OddFormat g_odd;
std::vector<float> g_odd_block;
std::uint64_t g_odd_allocations = 0;
class OddDevice final : public a::Device {
public:
    OddDevice(a::RenderFn render, void* user) : render_(render), user_(user) {}
    bool start(std::string&) override { return true; }
    void stop() noexcept override {}
    a::DeviceInfo info() const override {
        a::DeviceInfo i;
        i.backend = "odd";
        i.name = "an odd layout";
        i.rate = 48000;
        i.channels = g_odd.channels;
        i.speakers = g_odd.speakers;
        i.period_frames = i.buffer_frames = 256;
        return i;
    }
    bool pulled() const noexcept override { return true; }
    void pull(std::uint32_t frames) noexcept override {
        const std::uint32_t channels = g_odd.delivered != 0 ? g_odd.delivered : g_odd.channels;
        g_odd_block.assign(static_cast<std::size_t>(frames) * channels, 1.0f);
        jage::test_alloc::start();
        render_(user_, g_odd_block.data(), frames, channels, 0);
        g_odd_allocations += jage::test_alloc::stop().thread_count;
    }

private:
    a::RenderFn render_;
    void* user_;
};
std::unique_ptr<a::Device> make_odd(const a::DeviceDesc&, a::RenderFn render, void* user, std::string&) { return std::make_unique<OddDevice>(render, user); }

a::Engine& odd_engine(const OddFormat& format, std::uint32_t mixed) {
    a::register_device_backend("odd", &make_odd, false);
    g_odd = format;
    a::EngineDesc d;
    d.device = "odd";
    d.channels = mixed;
    return started(d);
}

std::vector<float> odd_frame(std::size_t channels) {
    return g_odd_block.size() < channels ? std::vector<float>{} : std::vector<float>(g_odd_block.end() - static_cast<std::ptrdiff_t>(channels), g_odd_block.end());
}
}  // namespace

JAGE_TEST(layouts, a_bed_reaches_every_layout_by_the_computed_gains) {
    for (const std::uint32_t bed : {6u, 8u})
        for (const std::uint32_t out : {1u, 2u, 4u, 6u, 8u}) {
            a::Engine& e = started(out);
            JAGE_CHECK(e.mix_channels() == out);
            const Tap tap(e);
            (void)e.play(clip_of(levels(bed, 48000)), looped(a::SpatialMode::TwoD));
            e.frame(0.1);
            const std::string what = std::to_string(bed) + " channels on " + std::to_string(out);
            JAGE_CHECK(e.stats().bed_parts == static_cast<int>(bed) && e.stats().voices == 1);
            JAGE_CHECK(matches(tap.last(), expected(labels(bed), labels(out), out), 1e-5, what.c_str()));
        }
    a::engine().stop();
}

// Bug: a callback with another channel count than the mixer's was silence, and a 5.1 endpoint heard stereo's order.
JAGE_TEST(layouts, a_device_with_any_channel_count_is_heard_by_the_computed_gains) {
    const a::ClipRef bed = clip_of(levels(8, 48000)), stereo = clip_of(levels(2, 48000));
    for (std::uint32_t channels = 1; channels <= 12; ++channels) {
        // the mixer in 7.1 folded to the device, and a stereo mixer whose callback gets more or fewer channels than the device reported
        a::Engine& e = odd_engine({channels, 0, 0}, 8);
        (void)e.play(bed, looped(a::SpatialMode::TwoD));
        e.frame(0.05);
        JAGE_CHECK(e.mix_channels() == 8 && e.device_info().channels == channels);
        JAGE_CHECK(matches(odd_frame(channels), expected(labels(8), labels(channels), channels), 1e-5, ("7.1 on " + std::to_string(channels)).c_str()));
        a::Engine& other = odd_engine({2, 0, channels}, 0);
        JAGE_CHECK(other.mix_channels() == 2);
        (void)other.play(stereo, looped(a::SpatialMode::TwoD));
        other.frame(0.05);
        JAGE_CHECK(matches(odd_frame(channels), expected(labels(2), labels(channels), channels), 1e-5, ("stereo on " + std::to_string(channels)).c_str()));
    }
    // speakers in places of their own: a 5.1 with its surrounds behind, a front with a back centre, and masks that name too many or none known
    struct Case { std::uint32_t channels, mask, mixed; Labels at; };
    for (const Case& c : {Case{6, 0x3F, 6, {"FL", "FR", "FC", "LFE", "BL", "BR"}}, Case{4, 0x107, 2, {"FL", "FR", "FC", "BC"}}, Case{2, 0x3F, 2, {"FL", "FR"}}, Case{2, 0x80000000u, 2, {"FL", "FR"}}}) {
        a::Engine& e = odd_engine({c.channels, c.mask, 0}, 0);
        JAGE_CHECK(e.mix_channels() == c.mixed);
        const a::ClipRef clip = c.mixed == 6 ? clip_of(levels(6, 48000)) : stereo;
        (void)e.play(clip, looped(a::SpatialMode::TwoD));
        e.frame(0.05);
        JAGE_CHECK(matches(odd_frame(c.channels), expected(labels(c.mixed), c.at, c.channels), 1e-5, "a mask of its own"));
    }
    a::engine().stop();
}

JAGE_TEST(layouts, a_stereo_sound_leaves_a_stereo_output_as_its_own_samples) {
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 2;
    pcm.samples.resize(std::size_t{4800} * 2);
    for (std::size_t i = 0; i < pcm.samples.size(); ++i) pcm.samples[i] = 0.3f * std::sin(static_cast<float>(i) * 0.37f) + 0.001f;
    a::Engine& e = started();
    const Tap tap(e);
    a::PlaybackParams params = looped(a::SpatialMode::TwoD);
    params.loop = false;
    (void)e.play(clip_of(pcm), params);
    e.frame(0.1);
    JAGE_CHECK(tap.channels == 2 && tap.samples.size() == pcm.samples.size());
    std::size_t other = 0;
    for (std::size_t i = 0; i < std::min(tap.samples.size(), pcm.samples.size()); ++i) other += tap.samples[i] == pcm.samples[i] ? 0 : 1;
    if (other != 0) std::printf("    %zu of %zu samples differ\n", other, pcm.samples.size());
    JAGE_CHECK(other == 0);
    e.stop();
}

JAGE_TEST(layouts, the_players_speaker_choice_folds_a_71_output_and_outlives_it) {
    const std::vector<std::pair<std::uint32_t, Labels>> choices{{2, labels(2)}, {4, labels(4)}, {6, {"FL", "FR", "FC", "LFE", "BL", "BR"}}};
    for (const auto& [count, to] : choices) {
        a::Engine& e = a::engine();
        if (e.running()) e.stop();
        e.reset();
        e.set_speaker_channels(count);  // before the output opens: a loaded setting comes first
        a::EngineDesc d;
        d.device = "offline";
        d.channels = 8;
        std::string error;
        JAGE_CHECK(e.start(d, error));
        const Tap tap(e);
        (void)e.play(clip_of(levels(8, 48000)), looped(a::SpatialMode::TwoD));
        e.frame(0.05);
        std::vector<double> want(8, 0.0);
        const std::vector<double> folded = expected(labels(8), to, to.size());
        for (std::size_t o = 0; o < 8; ++o)
            if (const auto at = std::find(to.begin(), to.end(), labels(8)[o]); at != to.end()) want[o] = folded[static_cast<std::size_t>(at - to.begin())];
        JAGE_CHECK(matches(tap.last(), want, 1e-5, ("the choice " + std::to_string(count)).c_str()));
        // mono: the mean of the stereo fold on both fronts
        e.set_speaker_channels(1);
        e.frame(0.05);
        std::vector<double> mono(8, 0.0);
        mono[0] = mono[1] = expected(labels(8), labels(1), 1)[0];
        JAGE_CHECK(matches(tap.last(), mono, 1e-5, "mono"));
    }
    a::engine().set_speaker_channels(0);
    a::engine().stop();
}

namespace {
// An endpoint that runs on a thread of its own, about five times as fast as its rate or at it, and that changes its layout, goes or refuses to open.
std::atomic<std::int64_t> g_period_ns{1'000'000};
std::atomic<std::uint32_t> g_endpoint{2};
std::atomic<int> g_opened{0}, g_gone{0};  // the outputs opened so far, and how many of them run no more
std::atomic<bool> g_refuses{false};
std::atomic<int> g_refusals{0};
std::atomic<int> g_first_refusals{0};  // of opens that may say why: DeviceDesc::again was not set
std::atomic<bool> g_holds{false};  // an open that does not return
std::atomic<int> g_held{0}, g_live{0};  // the opens that wait, the outputs there are
struct Heard {
    std::mutex mutex;
    std::uint32_t channels = 0;
    bool sounded = false;
    std::uint64_t silent = 0;  // blocks without a sound after the first one with it
    std::vector<float> last;
};
std::mutex g_heard_mutex;
std::vector<std::shared_ptr<Heard>> g_heard;
class LiveDevice final : public a::Device {
public:
    LiveDevice(a::RenderFn render, void* user) : render_(render), user_(user), channels_(g_endpoint.load()), number_(g_opened++), heard_(std::make_shared<Heard>()) {
        heard_->channels = channels_;
        ++g_live;
        const std::lock_guard lock(g_heard_mutex);
        g_heard.push_back(heard_);
    }
    ~LiveDevice() override { stop(); --g_live; }
    bool start(std::string& error) override {
        quit_.store(false);
        if (p::start_thread_with_stack(p::ThreadKind::Service, std::size_t{256} << 10, [](void* self) { static_cast<LiveDevice*>(self)->run(); }, this, thread_)) return true;
        error = "no thread";
        return false;
    }
    void stop() noexcept override {
        quit_.store(true);
        if (thread_.joinable) p::join_thread(thread_);
    }
    a::DeviceInfo info() const override {
        a::DeviceInfo i;
        i.backend = "live";
        i.name = "a changing endpoint";
        i.rate = 48000;
        i.channels = channels_;
        i.period_frames = i.buffer_frames = 256;
        return i;
    }

private:
    void run() {
        std::vector<float> block(std::size_t{256} * channels_);
        while (!quit_.load()) {
            if (number_ < g_gone.load()) { p::sleep_ns(1'000'000); continue; }
            render_(user_, block.data(), 256, channels_, 0);
            const bool loud = std::any_of(block.begin(), block.end(), [](float v) { return v != 0.0f; });
            {
                const std::lock_guard lock(heard_->mutex);
                if (heard_->sounded && !loud) ++heard_->silent;
                heard_->sounded = heard_->sounded || loud;
                heard_->last.assign(block.end() - static_cast<std::ptrdiff_t>(channels_), block.end());
            }
            changed_.store(g_endpoint.load() != channels_, std::memory_order_release);
            p::sleep_ns(g_period_ns.load());
        }
    }
    a::RenderFn render_;
    void* user_;
    std::uint32_t channels_;
    int number_;
    std::shared_ptr<Heard> heard_;
    std::atomic<bool> quit_{false};
    p::ThreadHandle thread_{};
};
std::unique_ptr<a::Device> make_live(const a::DeviceDesc& d, a::RenderFn render, void* user, std::string& error) {
    if (g_holds.load()) {
        ++g_held;
        while (g_holds.load()) p::sleep_ns(1'000'000);
        --g_held;
    }
    if (g_refuses.load()) {
        if (!d.again) ++g_first_refusals;
        ++g_refusals;
        error = "the endpoint is busy";
        return nullptr;
    }
    return std::make_unique<LiveDevice>(render, user);
}
// A stereo endpoint that takes every open, and nothing heard yet.
void fresh_endpoint(std::int64_t period_ns = 1'000'000) {
    g_period_ns.store(period_ns);
    g_endpoint.store(2);
    g_opened.store(0);
    g_gone.store(0);
    g_refuses.store(false);
    g_refusals.store(0);
    g_first_refusals.store(0);
    const std::lock_guard lock(g_heard_mutex);
    g_heard.clear();
}
// Frames until `done`, at most 10 s: a hang deadline.
template <typename Done>
bool until(a::Engine& e, Done&& done) {
    for (int i = 0; i < 10000 && !done(); ++i) {
        e.frame(1.0 / 60);
        p::sleep_ns(1'000'000);
    }
    return done();
}
// The endpoint in the place of the platform's own backends while it lives, so an empty device name opens it.
class EndpointIsDefault {
public:
    EndpointIsDefault() {
        constexpr std::array<std::string_view, 6> kOwn{"coreaudio", "wasapi", "pulse", "alsa", "aaudio", "opensles"};
        for (const std::string& name : a::device_backends())
            if (std::find(kOwn.begin(), kOwn.end(), name) != kOwn.end()) own_.emplace_back(name, a::register_device_backend(name, &make_live, true));
        if (own_.empty()) (void)a::register_device_backend("live", &make_live, true);
    }
    ~EndpointIsDefault() {
        for (const auto& [name, factory] : own_) (void)a::register_device_backend(name, factory, true);
        (void)a::register_device_backend("live", &make_live, false);
    }
    [[nodiscard]] int backends() const { return std::max(1, static_cast<int>(own_.size())); }
    EndpointIsDefault(const EndpointIsDefault&) = delete;
    EndpointIsDefault& operator=(const EndpointIsDefault&) = delete;
private:
    std::vector<std::pair<std::string, a::DeviceFactory>> own_;
};
std::shared_ptr<Heard> heard(std::size_t i) {
    const std::lock_guard lock(g_heard_mutex);
    return i < g_heard.size() ? g_heard[i] : nullptr;
}
bool sounds(const std::shared_ptr<Heard>& h) {
    if (h == nullptr) return false;
    const std::lock_guard lock(h->mutex);
    return h->sounded;
}
}  // namespace

JAGE_TEST(layouts, a_changed_endpoint_is_opened_beside_the_running_output_and_every_voice_goes_on) {
    a::register_device_backend("live", &make_live, false);
    fresh_endpoint();
    a::EngineDesc d;
    d.device = "live";
    a::Engine& e = started(d);
    const a::VoiceHandle voice = e.play(clip_of(levels(6, 48000)), looped(a::SpatialMode::TwoD));
    JAGE_CHECK(until(e, [&] { return sounds(heard(0)); }));
    std::uint64_t frames = e.mixer_frames();
    std::size_t opened = 1;
    for (const std::uint32_t channels : {6u, 1u, 8u}) {
        // the first try finds the endpoint busy: the running output goes on, converted
        g_refuses.store(true);
        const std::uint32_t before = e.mix_channels();
        g_endpoint.store(channels);
        for (int i = 0; i < 30; ++i) { e.frame(1.0 / 60); p::sleep_ns(1'000'000); }
        JAGE_CHECK(e.mix_channels() == before && e.active(voice));
        g_refuses.store(false);
        JAGE_CHECK(until(e, [&] { return e.mix_channels() == channels; }));
        ++opened;
        JAGE_CHECK(until(e, [&] { return sounds(heard(opened - 1)); }));
        JAGE_CHECK(e.active(voice) && e.stats().bed_parts == 6 && e.mixer_frames() >= frames);
        frames = e.mixer_frames();
        for (int i = 0; i < 20; ++i) { e.frame(1.0 / 60); p::sleep_ns(1'000'000); }
        const std::shared_ptr<Heard> before_it = heard(opened - 2), now = heard(opened - 1);
        JAGE_CHECK(before_it != nullptr && now != nullptr);
        if (before_it == nullptr || now == nullptr) break;
        const std::scoped_lock lock(before_it->mutex, now->mutex);
        std::printf("    %u channels after %u: %llu silent blocks on the output before it, %llu on the new one\n", now->channels, before_it->channels, static_cast<unsigned long long>(before_it->silent),
                    static_cast<unsigned long long>(now->silent));
        JAGE_CHECK(now->channels == channels && before_it->silent == 0 && now->silent == 0);
        JAGE_CHECK(matches(now->last, expected(labels(6), labels(channels), channels), 1e-5, "the endpoint's new layout"));
    }
    e.stop();
    g_endpoint.store(2);
}

// Bug: behind a refused default endpoint the null device opens, and the director left the running output for it: silence for good.
JAGE_TEST(layouts, a_default_endpoint_that_refuses_costs_the_running_output_nothing) {
    const EndpointIsDefault stands_in;
    fresh_endpoint();
    a::Engine& e = started(a::EngineDesc{}, true);
    JAGE_CHECK(e.device_info().backend == "live");
    const a::VoiceHandle voice = e.play(constant(0.1f), looped(a::SpatialMode::TwoD));
    JAGE_CHECK(until(e, [&] { return sounds(heard(0)); }));
    g_refuses.store(true);
    g_endpoint.store(6);
    // more than one round of the director, each refused by every backend the platform has
    JAGE_CHECK(until(e, [&] { return g_refusals.load() >= 4; }));
    JAGE_CHECK(e.device_info().backend == "live" && e.mix_channels() == 2 && e.active(voice));
    g_refuses.store(false);
    JAGE_CHECK(until(e, [&] { return e.mix_channels() == 6; }));
    JAGE_CHECK(until(e, [&] { return sounds(heard(1)); }) && e.device_info().backend == "live" && e.active(voice));
    // a null device asked for by its name is an output like any other
    e.stop();
    a::EngineDesc null;
    null.device = "null";
    JAGE_CHECK(started(null).device_info().backend == "null");
    a::engine().stop();
    g_endpoint.store(2);
}

namespace {
// A track of two stems and a looped sound that began together, and how far they are from where the mixer's clock puts them.
struct Playing {
    a::Engine& e;
    a::VoiceHandle voice;
    double track_at = 0, voice_at = 0, apart = 0;  // apart: the sound ahead of the track since both began
    explicit Playing(a::Engine& engine) : e(engine) {
        jage::assets::AudioClip pcm;
        pcm.sample_rate = 48000;
        pcm.channels = 1;
        pcm.samples.assign(std::size_t{48000} * 60, 0.05f);
        const a::ClipRef clip = clip_of(pcm);
        a::MusicTrackDesc track;
        track.id = "theme";
        track.stems = {a::Stem{clip, "drums"}, a::Stem{clip, "strings"}};
        e.music().play(e.define_track(track), 0);
        voice = e.play(clip, looped(a::SpatialMode::TwoD));
        JAGE_CHECK(until(e, [&] { return e.music().stem_time("drums") > 0 && e.voice(voice).time > 0; }));
        track_at = clock() - e.music().stem_time("drums");
        voice_at = clock() - e.voice(voice).time;
    }
    [[nodiscard]] double clock() const { return static_cast<double>(e.mixer_frames()) / 48000; }
    // both once they sound on the output that runs now
    void goes_on(const char* where) {
        JAGE_CHECK(until(e, [&] { return e.music().stem_playing("drums") && e.music().stem_time("drums") > 0 && e.voice(voice).real; }));
        for (int i = 0; i < 10; ++i) { e.frame(1.0 / 60); p::sleep_ns(1'000'000); }
        const double now = clock(), track = now - track_at - e.music().stem_time("drums"), sound = now - voice_at - e.voice(voice).time;
        apart = track - sound;
        std::printf("    %s: %.3f s on the clock, the track %.3f s and the sound %.3f s behind it\n", where, now, track, sound);
        JAGE_CHECK(std::fabs(track) < 0.25 && std::fabs(sound) < 0.25);
        JAGE_CHECK(std::fabs(e.music().stem_time("drums") - e.music().stem_time("strings")) * 48000 <= 1024);
    }
};
constexpr std::int64_t kRealTime = 256'000'000'000 / 48000;
// Every output there is goes: the one that runs calls back no more, and none opens.
void outputs_go() {
    g_refuses.store(true);
    g_gone.store(g_opened.load());
}
}  // namespace

// Bug: a game started without an output stayed silent until a restart, whatever was plugged in.
JAGE_TEST(layouts, a_game_started_without_an_output_sounds_once_one_appears) {
    const EndpointIsDefault stands_in;
    fresh_endpoint(kRealTime);
    outputs_go();
    a::Engine& e = started(a::EngineDesc{}, true);
    JAGE_CHECK(e.device_info().backend == "null");
    Playing playing(e);
    a::PlaybackParams once = looped(a::SpatialMode::TwoD);
    once.loop = false;
    const a::VoiceHandle shot = e.play(constant(0.8f), once);  // a second
    // looked for again and again, while the time runs on without an output. Bug: each look left a thread's profiler ring behind
    JAGE_CHECK(until(e, [&] { return g_refusals.load() >= 2; }));
    const std::size_t rings = jage::core::profiler_ring_bytes();
    JAGE_CHECK(until(e, [&] { return playing.clock() > 1.5 && g_refusals.load() >= 6; }));
    JAGE_CHECK(e.device_info().backend == "null" && !e.active(shot));
    // an output that opens and calls back nothing is none
    g_gone.store(1);
    g_refuses.store(false);
    JAGE_CHECK(until(e, [&] { return g_opened.load() == 1; }));
    g_refuses.store(true);
    JAGE_CHECK(until(e, [&] { return g_live.load() == 0; }));
    JAGE_CHECK(e.device_info().backend == "null" && jage::core::profiler_ring_bytes() == rings);
    g_refuses.store(false);
    JAGE_CHECK(until(e, [&] { return e.device_info().backend == "live"; }));
    JAGE_CHECK(until(e, [&] { return sounds(heard(1)); }));
    playing.goes_on("an output appeared");
    // a null device asked for by its name stays, however many outputs there are
    e.stop();
    a::EngineDesc null;
    null.device = "null";
    (void)started(null);
    const int opened = g_opened.load();
    const double from = e.time();
    JAGE_CHECK(until(e, [&] { return e.time() > from + 7; }));
    JAGE_CHECK(e.device_info().backend == "null" && g_opened.load() == opened);
    e.stop();
}

// Bug: when the last output went, its device stayed for good: the sounds stood still, and on ALSA nothing played again.
JAGE_TEST(layouts, a_lost_output_costs_no_time_and_the_next_one_is_taken) {
    const EndpointIsDefault stands_in;
    for (const bool recorded : {false, true}) {
        fresh_endpoint(kRealTime);
        a::Engine& e = started(a::EngineDesc{}, true);
        JAGE_CHECK(e.device_info().backend == "live");
        Playing playing(e);
        std::optional<Tap> tap;
        if (recorded) tap.emplace(e);
        const std::uint64_t tapped = e.mixer_frames();
        // the second loss is one of the output that came after the first
        for (std::size_t loss = 0; loss < (recorded ? 1u : 2u); ++loss) {
            outputs_go();
            const int refused = g_refusals.load();
            const double lost = playing.clock();
            JAGE_CHECK(until(e, [&] { return e.device_info().backend == "null"; }));
            // the null device takes over after two seconds without a block, and they count
            JAGE_CHECK(playing.clock() > lost + 1.9);
            playing.goes_on("the output went");
            JAGE_CHECK(until(e, [&] { return g_refusals.load() >= refused + 4; }) && e.device_info().backend == "null");
            g_refuses.store(false);
            JAGE_CHECK(until(e, [&] { return e.device_info().backend == "live"; }));
            JAGE_CHECK(until(e, [&] { return sounds(heard(loss + 1)); }));
            playing.goes_on("another one came");
        }
        if (recorded) {
            e.frame(0);
            const double file = static_cast<double>(tap->frames()) / 48000, passed = static_cast<double>(e.mixer_frames() - tapped) / 48000;
            std::printf("    the recording holds %.3f s of %.3f s\n", file, passed);
            JAGE_CHECK(std::fabs(file - passed) < 0.25);
        }
        tap.reset();
        e.stop();
    }
}

// The game pauses as its output goes: what a pause holds stands, the rest goes on through the time without a block.
JAGE_TEST(layouts, a_pause_holds_its_sounds_through_a_lost_output) {
    const EndpointIsDefault stands_in;
    fresh_endpoint(kRealTime);
    a::Engine& e = started(a::EngineDesc{}, true);
    Playing playing(e);
    a::PlaybackParams menu = looped(a::SpatialMode::TwoD);
    menu.ignore_pause = true;
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(std::size_t{48000} * 60, 0.05f);
    const a::VoiceHandle through = e.play(clip_of(pcm), menu);
    JAGE_CHECK(until(e, [&] { return e.voice(through).time > 0.05; }));
    e.set_paused(true);
    for (int i = 0; i < 100; ++i) { e.frame(1.0 / 60); p::sleep_ns(1'000'000); }
    const double held = e.voice(playing.voice).time, stem = e.music().stem_time("drums"), ran = e.voice(through).time, from = playing.clock();
    outputs_go();
    JAGE_CHECK(until(e, [&] { return e.device_info().backend == "null"; }));
    JAGE_CHECK(until(e, [&] { return playing.clock() > from + 2.5; }));
    const double passed = playing.clock() - from;
    std::printf("    %.3f s passed: the held sound went on by %.3f s, the track by %.3f s, the one a pause leaves alone by %.3f s\n", passed, e.voice(playing.voice).time - held, e.music().stem_time("drums") - stem, e.voice(through).time - ran);
    JAGE_CHECK(std::fabs(e.voice(playing.voice).time - held) < 0.05 && std::fabs(e.music().stem_time("drums") - stem) < 0.05 && std::fabs(e.voice(through).time - ran - passed) < 0.25);
    e.set_paused(false);
    g_refuses.store(false);
    JAGE_CHECK(until(e, [&] { return e.device_info().backend == "live" && e.voice(playing.voice).time > held + 0.2 && e.music().stem_time("drums") > stem + 0.2; }));
    JAGE_CHECK(std::fabs((e.voice(playing.voice).time - held) - (e.music().stem_time("drums") - stem)) < 0.1);
    e.stop();
}

// A look for an output hangs in the system's open: a quit does not wait for it, and what it opens then goes with it.
JAGE_TEST(layouts, a_quit_waits_for_no_look_for_an_output) {
    const EndpointIsDefault stands_in;
    fresh_endpoint(kRealTime);
    outputs_go();
    a::Engine& e = started(a::EngineDesc{}, true);
    JAGE_CHECK(e.device_info().backend == "null");
    g_holds.store(true);
    JAGE_CHECK(until(e, [&] { return g_held.load() == 1; }));
    const std::int64_t asked = p::monotonic_ns();
    e.stop();
    std::printf("    the quit took %.1f ms\n", static_cast<double>(p::monotonic_ns() - asked) / 1e6);
    JAGE_CHECK(!e.running() && g_held.load() == 1 && g_live.load() == 0);
    const int opened = g_opened.load();
    g_refuses.store(false);
    g_gone.store(0);
    g_holds.store(false);
    const jage::test::HangDeadline deadline(10);
    while ((g_opened.load() == opened || g_live.load() != 0) && deadline.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(g_opened.load() == opened + 1 && g_live.load() == 0 && !e.running());
}

// The default output changes for one with other speakers while the game plays. Bug: every change put the sounds a frame ahead of the music.
JAGE_TEST(layouts, another_default_output_takes_the_sounds_over_where_they_are) {
    const EndpointIsDefault stands_in;
    fresh_endpoint(kRealTime);
    a::Engine& e = started(a::EngineDesc{}, true);
    Playing playing(e);
    JAGE_CHECK(until(e, [&] { return playing.clock() > 1; }));
    std::size_t outputs = 1;
    for (const std::uint32_t channels : {6u, 2u, 8u, 2u, 6u}) {
        g_endpoint.store(channels);
        JAGE_CHECK(until(e, [&] { return e.mix_channels() == channels; }));
        JAGE_CHECK(until(e, [&] { return sounds(heard(outputs)); }));
        ++outputs;
        playing.goes_on("another default output");
    }
    JAGE_CHECK(std::fabs(playing.apart) < 0.04);
    JAGE_CHECK(e.device_info().backend == "live");
    e.stop();
    g_endpoint.store(2);
}

// Bug: an output that moved played the voices on at once and the stems a schedule's lead late.
JAGE_TEST(layouts, the_stems_of_a_track_go_on_with_the_output) {
    a::register_device_backend("live", &make_live, false);
    fresh_endpoint();
    a::EngineDesc d;
    d.device = "live";
    d.schedule_lead = 0.5;  // far past what a busy machine's threads lose
    a::Engine& e = started(d);
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(std::size_t{48000} * 30, 0.05f);
    const a::ClipRef clip = clip_of(pcm);
    a::MusicTrackDesc track;
    track.id = "theme";
    track.stems = {a::Stem{clip, "drums"}, a::Stem{clip, "strings"}};
    a::Music& music = e.music();
    music.play(e.define_track(track), 0);
    JAGE_CHECK(until(e, [&] { return music.stem_time("drums") > 0.05; }));
    g_endpoint.store(6);
    JAGE_CHECK(until(e, [&] { return e.mix_channels() == 6; }));
    const std::uint64_t moved = e.mixer_frames();
    const double head = music.stem_time("drums");
    JAGE_CHECK(until(e, [&] { return music.stem_time("drums") >= head + 1; }));
    const double passed = static_cast<double>(e.mixer_frames() - moved) / 48000, played = music.stem_time("drums") - head;
    std::printf("    %.3f s of the stems in %.3f s of the new output\n", played, passed);
    JAGE_CHECK(passed - played < 0.25 && std::fabs(music.stem_time("drums") - music.stem_time("strings")) * 48000 <= 1024);
    e.stop();
    g_endpoint.store(2);
}

// Bug: lifted stems that found no free mixer voice in the first frame began the track again at 0.
JAGE_TEST(layouts, lifted_stems_without_a_free_voice_keep_their_place) {
    a::Engine& e = started(2);
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(std::size_t{48000} * 30, 0.05f);
    const a::ClipRef clip = clip_of(pcm);
    a::MusicTrackDesc track;
    track.id = "theme";
    track.stems = {a::Stem{clip, "drums"}, a::Stem{clip, "strings"}};
    a::Music& music = e.music();
    music.play(e.define_track(track), 0);
    for (int i = 0; i < 60; ++i) e.frame(1.0 / 60);
    const double head = music.stem_time("drums");
    JAGE_CHECK(head > 0.5);
    std::vector<a::Engine::Impl::SlotRec*> taken;
    for (a::Engine::Impl::SlotRec& s : e.impl().slots)
        if (!s.used) { s.used = true; taken.push_back(&s); }
    music.lift();
    music.update(0);
    JAGE_CHECK(music.stem_time("drums") == 0);  // no voice, no position
    for (a::Engine::Impl::SlotRec* s : taken) s->used = false;
    music.update(0);
    std::printf("    the stems stood at %.4f s and go on at %.4f and %.4f s\n", head, music.stem_time("drums"), music.stem_time("strings"));
    JAGE_CHECK(std::fabs(music.stem_time("drums") - head) * 48000 <= 1 && std::fabs(music.stem_time("strings") - head) * 48000 <= 1);
    e.stop();
}

JAGE_TEST(layouts, a_generator_feeds_its_voice_on_after_the_endpoint_changed) {
    a::register_device_backend("live", &make_live, false);
    fresh_endpoint();
    a::EngineDesc d;
    d.device = "live";
    a::Engine& e = started(d);
    const auto starts = std::make_shared<std::atomic<int>>(0);
    const a::VoiceHandle voice = e.play_stream([starts](std::span<float> samples, std::uint64_t first, std::uint32_t) {
        if (first == 0) ++*starts;
        std::fill(samples.begin(), samples.end(), 0.25f);
    });
    JAGE_CHECK(voice.valid());
    // the endpoint outruns its rate, so a gap may fade the level for a moment: at most 10 s of waiting, a hang deadline
    const auto plays = [&](std::size_t output, std::uint32_t channels) {
        for (int i = 0; i < 10000; ++i) {
            e.frame(1.0 / 60);
            p::sleep_ns(1'000'000);
            const std::shared_ptr<Heard> h = heard(output);
            if (h == nullptr) continue;
            const std::lock_guard lock(h->mutex);
            if (h->last.size() != channels) continue;
            bool same = true;
            for (std::uint32_t c = 0; c < channels; ++c) same = same && std::fabs(h->last[c] - (c < 2 ? 0.25f : 0.0f)) < 1e-4f;
            if (same) return true;
        }
        return false;
    };
    JAGE_CHECK(plays(0, 2));
    g_endpoint.store(6);
    JAGE_CHECK(plays(1, 6) && e.mix_channels() == 6);
    JAGE_CHECK(e.active(voice) && starts->load() == 1);
    e.stop();
    g_endpoint.store(2);
}

JAGE_TEST(beds, the_channels_of_a_bed_stay_on_one_frame) {
    // one impulse at the clip's frame 100 in every channel, started inside a block and at a pitch of its own
    a::Engine& e = started(6);
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 6;
    pcm.samples.assign(std::size_t{4800} * 6, 0.0f);
    for (std::size_t c = 0; c < 6; ++c) pcm.samples[100 * 6 + c] = 0.1f;
    const Tap tap(e);
    a::PlayOptions options;
    options.delay = 0.0123;
    options.pitch_scale = 1.25f;
    (void)e.play(clip_of(pcm), looped(a::SpatialMode::TwoD), options);
    e.frame(0.2);
    std::size_t apart = 0, heard_frames = 0;
    for (std::size_t f = 0; f < tap.frames(); ++f) {
        heard_frames += tap.at(f, 0) != 0.0f ? 1 : 0;
        for (std::size_t c = 1; c < 6; ++c) apart += tap.at(f, c) != tap.at(f, 0) ? 1 : 0;
    }
    std::printf("    %zu frames with a sound, %zu samples apart from the first channel's\n", heard_frames, apart);
    JAGE_CHECK(heard_frames > 0 && apart == 0);
    e.stop();
}

JAGE_TEST(beds, a_late_stream_holds_every_channel_at_the_same_frame) {
    a::Mixer m(48000, 6);
    a::Clip clip;
    clip.info.rate = 48000;
    clip.info.channels = 1;
    clip.info.frames = 100000;
    const auto value = [](std::uint64_t i) { return static_cast<float>(i + 1) * 1e-5f; };
    std::array<a::Stream, 6> streams;
    const auto deliver = [&](std::size_t c, std::uint64_t to) {
        for (std::uint64_t i = streams[c].written.load(); i < to; ++i) streams[c].ring[i % streams[c].capacity] = value(i);
        streams[c].written.store(to);
    };
    for (std::size_t c = 0; c < 6; ++c) {
        a::Stream& s = streams[c];
        s.clip = a::ClipRef(&clip, [](const a::Clip*) {});
        s.channels = 1;
        s.capacity = 2048;
        s.ring.assign(2048, 0.0f);
        a::Command start;
        start.type = a::CommandType::Start;
        start.slot = static_cast<std::uint16_t>(c);
        start.generation = 1;
        start.start = {&clip, &s, 0, 0, false, true, false, static_cast<std::uint8_t>(c), 6, false, 0, a::VoiceCurve::none(), a::VoiceCurve::none()};
        a::Command params;
        params.type = a::CommandType::Params;
        params.slot = start.slot;
        params.generation = 1;
        params.params.gains[0][c] = 1;
        params.params.step = 1;
        params.params.shadow_hz[0] = params.params.shadow_hz[1] = 20000;
        JAGE_CHECK(m.commands.push(start) && m.commands.push(params));
        deliver(c, c == 4 ? 100 : 600);
    }
    std::vector<float> out(std::size_t{256} * 6);
    const auto apart = [&] {
        std::size_t n = 0;
        for (std::size_t f = 0; f < 256; ++f) for (std::size_t c = 1; c < 6; ++c) n += out[f * 6 + c] != out[f * 6] ? 1 : 0;
        return n;
    };
    m.render(out.data(), 256, 0);
    // the one short ring stops them all, and one voice starved, not six
    JAGE_CHECK(apart() == 0 && std::fabs(out[50 * 6] - value(50)) < 1e-6f && out[200 * 6] == 0.0f);
    JAGE_CHECK(m.stream_underruns.load() == 1);
    deliver(4, 600);
    const std::uint64_t at = m.fb[0].position.load();
    m.render(out.data(), 256, 0);
    JAGE_CHECK(apart() == 0 && std::fabs(out[0] - value(at)) < 1e-6f && std::fabs(out[255 * 6 + 5] - value(at + 255)) < 1e-6f);
}

// A bed's effects run per channel: the voice lasts until the last one died away, and a changed value reaches every channel.
JAGE_TEST(beds, an_echo_runs_on_every_channel_and_ends_with_the_last) {
    a::Engine& e = started(6);
    jage::assets::AudioClip pcm = levels(6, 4800);
    for (std::size_t f = 0; f < 4800; ++f) {
        pcm.samples[f * 6 + 3] = 0;                                              // a channel that is silent from the start
        if (f >= 960) for (std::size_t c = 0; c < 6; ++c) pcm.samples[f * 6 + c] = 0;
    }
    a::PlaybackParams params = looped(a::SpatialMode::TwoD);
    params.loop = false;
    a::PlayOptions options;
    options.effects.push_back(a::default_effect(a::dsp::EffectType::Echo, "echo"));
    options.effects[0].values[a::dsp::Echo::kTimeMs] = 150;
    options.effects[0].values[a::dsp::Echo::kFeedback] = 0.5f;
    options.effects[0].mix = 0.5f;
    const Tap tap(e);
    const a::VoiceHandle v = e.play(clip_of(pcm), params, options);
    for (int i = 0; i < 12; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(e.active(v) && e.stats().bed_parts == 6);  // 0.2 s: past the clip's 0.1 s
    options.effects[0].values[a::dsp::Echo::kFeedback] = 0.8f;
    JAGE_CHECK(e.set_effects(v, options.effects));
    int frames = 0;
    for (; frames < 3600 && e.active(v); ++frames) e.frame(1.0 / 60);
    double worst = 0, repeat = 0, silent = 0;
    for (std::size_t f = 0; f < tap.frames(); ++f) {
        for (const std::size_t c : {1u, 2u, 4u, 5u})
            if (f < 28800) worst = std::max(worst, std::fabs(static_cast<double>(tap.at(f, c)) / static_cast<double>(level_of(c)) - static_cast<double>(tap.at(f, 0)) / static_cast<double>(level_of(0))));
        silent = std::max(silent, std::fabs(static_cast<double>(tap.at(f, 3))));
        if (f > 7200 && f < 8000) repeat = std::max(repeat, std::fabs(static_cast<double>(tap.at(f, 0))));
    }
    std::printf("    the channels' echoes differ by at most %.2g of their level, the first repeat %.4f, the voice ended %.1f s after the change\n", worst, repeat, frames / 60.0);
    JAGE_CHECK(worst < 1e-3 && repeat > 0.001 && silent == 0.0);
    JAGE_CHECK(!e.active(v) && frames > 30);
    e.frame(1.0 / 60);
    JAGE_CHECK(e.stats().bed_parts == 0);
    e.stop();
}

JAGE_TEST(beds, a_bed_heard_from_one_place_is_its_downmix_panned) {
    a::Engine& e = started(2);
    const Tap tap(e);
    a::PlayOptions ahead;
    ahead.position = {0, 0, -1};
    (void)e.play(clip_of(levels(6, 48000)), looped(a::SpatialMode::ThreeD), ahead);
    e.frame(0.1);
    // the fold that cannot clip: centre and surround 3 dB under the front pair, over their sum; from ahead each side gets cos 45 degrees of the mean
    const double front = 1 / (1 + 2 * kMinus3dB), rest = kMinus3dB * front;
    const auto level = [](std::size_t c) { return static_cast<double>(level_of(c)); };
    const double left = level(0) * front + (level(2) + level(4)) * rest, right = level(1) * front + (level(2) + level(5)) * rest;
    const double side = 0.5 * (left + right) * kMinus3dB;
    JAGE_CHECK(matches(tap.last(), {side, side}, 1e-5, "a 5.1 clip one metre ahead"));
    e.stop();
}

JAGE_TEST(beds, headphones_hear_a_beds_speakers_through_the_head_model) {
    a::EngineDesc d;
    d.binaural = true;
    a::Engine& e = started(d);
    const Tap tap(e);
    (void)e.play(clip_of(levels(6, 48000)), looped(a::SpatialMode::TwoD));
    e.frame(0.2);
    // a constant level passes the head's low-passes: what stays is 3 dB and the far ear's 0.3 of the sine
    const auto level = [](std::size_t c) { return static_cast<double>(level_of(c)); };
    const double front = 1 - 0.3 * std::sin(30 * kPi / 180), side = 1 - 0.3 * std::sin(110 * kPi / 180), middle = level(2) + level(3);
    const double left = kMinus3dB * (level(0) + level(1) * front + middle + level(4) + level(5) * side);
    const double right = kMinus3dB * (level(0) * front + level(1) + middle + level(4) * side + level(5));
    JAGE_CHECK(matches(tap.last(), {left, right}, 1e-4, "5.1 on headphones"));
    e.stop();
}

JAGE_TEST(beds, a_51_file_keeps_its_channels_in_memory_and_as_a_stream) {
    const jage::test::TempDir dir("audio-beds");
    const std::string path = dir.child("bed.wav");
    const jage::assets::AudioClip pcm = levels(6, 24000);
    JAGE_CHECK(p::write_file(path, jage::assets::encode_wav(pcm, 32)));
    std::string error;
    for (const bool streamed : {false, true}) {
        a::ClipPolicy policy;
        policy.stream_seconds = streamed ? 0.1 : 10.0;
        const a::ClipRef clip = a::load_runtime_clip_file(path, policy, error);
        JAGE_CHECK(clip != nullptr);
        if (clip == nullptr) continue;
        const a::ClipInfo info = a::clip_info(*clip);
        JAGE_CHECK(info.channels == 6 && info.frames == 24000 && info.streamed() == streamed);
        jage::assets::AudioClip back;
        JAGE_CHECK(a::clip_samples(*clip, back, error) && back.channels == 6 && back.samples.size() == pcm.samples.size());
        double worst = 0;
        for (std::size_t i = 0; i < back.samples.size(); ++i) worst = std::max(worst, std::fabs(static_cast<double>(back.samples[i] - pcm.samples[i])));
        JAGE_CHECK(worst < 2.0 / 32767);
        a::Engine& e = started(6);
        const Tap tap(e);
        (void)e.play(clip, looped(a::SpatialMode::TwoD));
        for (int i = 0; i < 12; ++i) {
            e.frame(1.0 / 60);
            if (info.streamed()) p::sleep_ns(5'000'000);  // the streamer fills its rings on a thread of its own
        }
        JAGE_CHECK(matches(tap.last(), expected(labels(6), labels(6), 6), 2e-4, info.streamed() ? "the streamed file" : "the file in memory"));
        e.stop();
    }
}

// Bug: every fold to stereo took the channels by even and odd, so a centre was heard on the left alone.
JAGE_TEST(beds, a_centre_channel_folds_to_both_sides) {
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 3;
    pcm.samples.assign(std::size_t{4800} * 3, 0.0f);
    for (std::size_t f = 0; f < 4800; ++f) pcm.samples[f * 3 + 2] = 0.5f;
    std::string error;
    const a::ClipRef clip = a::make_clip(pcm, a::ClipFormat::Float32, "centre", error);
    float window[2]{};
    JAGE_CHECK(clip != nullptr && a::clip_info(*clip).channels == 2 && a::clip_read_samples(*clip, 100, 1, window, error));
    const double want = 0.5 * kMinus3dB / (1 + kMinus3dB);
    JAGE_CHECK(std::fabs(static_cast<double>(window[0]) - want) < 1e-6 && std::fabs(static_cast<double>(window[1]) - want) < 1e-6);
}

// A surround file at full scale in every channel, on stereo: nothing clips, and this is what the master's limiter takes away.
JAGE_TEST(beds, a_full_scale_file_does_not_clip_on_stereo) {
    for (const std::uint32_t channels : {6u, 8u}) {
        for (const bool alike : {true, false}) {
            jage::assets::AudioClip pcm;
            pcm.sample_rate = 48000;
            pcm.channels = static_cast<std::uint16_t>(channels);
            pcm.samples.resize(std::size_t{48000} * channels);
            for (std::size_t i = 0; i < pcm.samples.size(); ++i) {
                const std::size_t c = i % channels;
                pcm.samples[i] = static_cast<float>(std::sin(2 * kPi * (alike ? 220.0 : 180.0 + 217.0 * static_cast<double>(c)) * static_cast<double>(i / channels) / 48000));
            }
            a::Engine& e = started();
            const Tap tap(e);
            (void)e.play(clip_of(pcm), looped(a::SpatialMode::TwoD));
            e.frame(1.0);
            const Labels from = labels(channels), to = labels(2);
            double peak = 0, most = 0, sum = 0;
            std::size_t counted = 0;
            for (std::size_t f = 24000; f < std::min<std::size_t>(tap.frames(), 48000); ++f) {
                double want[2]{};
                for (std::size_t c = 0; c < channels; ++c)
                    for (std::size_t o = 0; o < 2; ++o) want[o] += static_cast<double>(pcm.samples[f * channels + c]) * share(to, from[c], to[o]) * kBedOnStereo[channels == 8 ? 1 : 0];
                const std::size_t o = std::fabs(want[0]) >= std::fabs(want[1]) ? 0 : 1;
                const double got = std::fabs(static_cast<double>(tap.at(f, o)));
                peak = std::max(peak, got);
                if (std::fabs(want[o]) < 0.1) continue;
                const double taken = -20 * std::log10(std::max(got, 1e-6) / std::fabs(want[o]));
                most = std::max(most, taken);
                sum += taken;
                ++counted;
            }
            std::printf("    %s, %s in every channel: peak %.3f, the limiter takes %.2f dB on average, %.2f at most\n", channels == 8 ? "7.1" : "5.1", alike ? "one sine" : "a sine of its own", peak,
                        counted == 0 ? 0.0 : sum / static_cast<double>(counted), most);
            JAGE_CHECK(counted > 1000 && peak > 0.9 && peak < 0.985 && most < kLimiterTakes[channels == 8 ? 1 : 0]);
        }
    }
    a::engine().stop();
}

namespace {
a::EngineDesc with_objects(std::string renderer, std::uint32_t channels = 2) {
    a::EngineDesc d;
    d.object_audio = true;
    d.object_renderer = std::move(renderer);
    d.channels = channels;
    return d;
}

// Pans the objects as the mixer would, into the mixer's own output, and notes what it was given.
std::uint64_t g_panned_blocks = 0, g_panned_wrong = 0;
std::uint32_t g_panning_places = 4;
class PanningObjects final : public a::ObjectRenderer {
public:
    a::ObjectInfo info() const override { return {"panning", "external speakers", 4, false}; }
    std::uint32_t places() const noexcept override { return g_panning_places; }
    void render(const a::ObjectBlock& block, float* out, std::uint32_t channels) noexcept override {
        ++g_panned_blocks;
        g_panned_wrong += block.frames == 0 || block.frames > a::kMaxObjectFrames || block.count > 4 ? 1 : 0;
        for (std::uint32_t k = 0; k < block.count; ++k) {
            g_panned_wrong += block.id[k] >= 4 || (k > 0 && block.id[k] <= block.id[k - 1]) ? 1 : 0;
            const a::Vec3 at = block.to[k];
            const float n = std::sqrt(at.x * at.x + at.y * at.y + at.z * at.z);
            const a::PanGains g = a::pan(n > 0 ? a::Vec3{at.x / n, at.y / n, at.z / n} : a::Vec3{}, channels, 0);
            for (std::uint32_t f = 0; f < block.frames; ++f) for (std::uint32_t c = 0; c < channels; ++c) out[f * channels + c] += block.samples[k][f] * g.g[c];
        }
    }
};
std::unique_ptr<a::ObjectRenderer> make_panning(const a::ObjectRendererDesc&, std::string&) { return std::make_unique<PanningObjects>(); }
JAGE_OBJECT_RENDERER("panning", &make_panning, false);

a::Engine& panning_engine() {
    g_panned_blocks = g_panned_wrong = 0;
    g_panning_places = 4;
    return started(with_objects("panning"));
}
}  // namespace

JAGE_TEST(objects, a_3d_voice_reaches_the_renderer_at_its_place_and_level) {
    a::Engine& e = started(with_objects("null"));
    JAGE_CHECK(e.object_renderer().name == "null" && e.object_renderer().external && e.stats().object_renderer == "null");
    const Tap tap(e);
    a::PlayOptions options;
    options.position = {3, 0, -4};
    const a::VoiceHandle v = e.play(constant(0.5f), looped(a::SpatialMode::ThreeD), options);
    (void)e.play(constant(0.01f), looped(a::SpatialMode::TwoD));  // no place of its own: it stays in the mix
    e.frame(0.05);
    std::vector<a::Engine::ObjectState> objects = e.objects();
    JAGE_CHECK(objects.size() == 1 && e.stats().objects == 1);
    if (objects.size() != 1) { e.stop(); return; }
    const auto lies_at = [](a::Vec3 got, a::Vec3 want) { return std::fabs(got.x - want.x) < 1e-4f && std::fabs(got.y - want.y) < 1e-4f && std::fabs(got.z - want.z) < 1e-4f; };
    // five metres away with a least distance of one: a fifth of the level
    JAGE_CHECK(objects[0].voice.index == v.index && lies_at(objects[0].position, {3, 0, -4}) && std::fabs(objects[0].peak - 0.1f) < 1e-5f);
    // a capture hears an external object panned beside the mix: 36.87 degrees to the right, whose sine is 0.6
    const double left = 0.1 * std::cos(1.6 * kPi / 4), right = 0.1 * std::sin(1.6 * kPi / 4);
    JAGE_CHECK(matches(tap.last(), {left + 0.01, right + 0.01}, 1e-5, "the capture"));
    // turned a quarter to the left, the listener has it behind at the right; the bus's volume goes with the object
    e.set_listener(a::Listener{{0, 0, 0}, {0, std::sin(static_cast<float>(kPi) / 4), 0, std::cos(static_cast<float>(kPi) / 4)}, {}, 1}, true);
    e.set_bus_volume(a::kMasterBus, 0.5f);
    for (int i = 0; i < 6; ++i) e.frame(0.05);
    objects = e.objects();
    JAGE_CHECK(objects.size() == 1 && lies_at(objects[0].position, {4, 0, 3}) && std::fabs(objects[0].peak - 0.05f) < 1e-4f);
    e.stop(v);
    e.frame(0.05);
    e.frame(0.05);
    JAGE_CHECK(e.objects().empty() && e.stats().objects == 0);
    e.stop();
}

JAGE_TEST(objects, a_voice_past_the_renderers_places_is_mixed_and_takes_the_next_free_one) {
    a::Engine& e = panning_engine();
    e.set_max_voices(16);
    a::PlayOptions ahead;
    ahead.position = {0, 0, -1};
    std::vector<a::VoiceHandle> voices;
    const Tap tap(e);
    for (int i = 0; i < 6; ++i) voices.push_back(e.play(constant(0.01f), looped(a::SpatialMode::ThreeD), ahead));
    e.frame(0.05);
    e.frame(0.05);
    // four at the renderer, two in the mix, all of them heard
    JAGE_CHECK(e.stats().objects == 4 && e.objects().size() == 4 && e.stats().real == 6);
    JAGE_CHECK(matches(tap.last(), {0.06 * kMinus3dB, 0.06 * kMinus3dB}, 1e-5, "six voices"));
    e.stop(voices[0]);
    for (int i = 0; i < 20; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(e.stats().objects == 4 && e.stats().real == 5);
    JAGE_CHECK(matches(tap.last(), {0.05 * kMinus3dB, 0.05 * kMinus3dB}, 1e-5, "five voices"));
    JAGE_CHECK(g_panned_blocks > 0 && g_panned_wrong == 0);
    e.stop();
}

// Bug: a renderer that came back with fewer objects left the voices on the lost ones silent.
JAGE_TEST(objects, a_renderer_that_loses_places_leaves_their_voices_to_the_mix) {
    a::Engine& e = panning_engine();
    a::PlayOptions ahead;
    ahead.position = {0, 0, -1};
    const Tap tap(e);
    for (int i = 0; i < 3; ++i) (void)e.play(constant(0.01f), looped(a::SpatialMode::ThreeD), ahead);
    for (const auto& [places, objects] : {std::pair{4u, 3}, std::pair{1u, 1}, std::pair{0u, 0}, std::pair{4u, 3}}) {
        g_panning_places = places;
        for (int i = 0; i < 20; ++i) e.frame(1.0 / 60);
        JAGE_CHECK(e.stats().objects == objects && e.stats().real == 3);
        JAGE_CHECK(matches(tap.last(), {0.03 * kMinus3dB, 0.03 * kMinus3dB}, 1e-5, "three voices"));
    }
    e.stop();
}

JAGE_TEST(objects, an_output_nobody_hears_takes_a_renderer_by_name_only) {
    for (const char* device : {"offline", "null"}) {
        a::EngineDesc d = with_objects("");
        d.device = device;
        JAGE_CHECK(started(d).object_renderer().name.empty());
        d = with_objects("panning");
        d.device = device;
        JAGE_CHECK(started(d).object_renderer().name == "panning");
    }
    a::engine().stop();
}

// An endpoint that stays away is asked again every two seconds: each backend may say why in the first round alone, and the engine names no null device it did not take.
JAGE_TEST(objects, an_endpoint_that_keeps_refusing_is_spoken_of_once) {
    struct Said {
        std::atomic<int> count{0};
        void* user = nullptr;
        jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    } said;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        auto& s = *static_cast<Said*>(to);
        if (d.message.find("object audio: ") != std::string_view::npos) ++s.count;
        if (s.before != nullptr) s.before(d, s.user);
    }, &said);
    {
        const EndpointIsDefault stands_in;
        fresh_endpoint();
        a::Engine& e = started(with_objects("", 0), true);
        const int opened = said.count.load();
        g_refuses.store(true);
        g_endpoint.store(6);
        JAGE_CHECK(until(e, [&] { return g_refusals.load() >= 8; }));  // two backends of a platform refuse in one round
        e.stop();
        JAGE_CHECK(g_first_refusals.load() == stands_in.backends() && said.count.load() == opened);
        fresh_endpoint();
    }
    jage::core::replace_diagnostic_sink(said.before, said.user);
}

JAGE_TEST(objects, a_voice_whose_bus_gets_an_effect_returns_to_the_mix_without_a_step) {
    a::Engine& e = panning_engine();
    a::BusDesc bus;
    bus.id = "world";
    (void)e.define_bus(bus);
    a::PlaybackParams params = looped(a::SpatialMode::ThreeD);
    params.bus = "world";
    a::PlayOptions ahead;
    ahead.position = {0, 0, -1};
    (void)e.play(constant(0.2f), params, ahead);
    e.frame(0.05);
    e.frame(0.05);
    JAGE_CHECK(e.stats().objects == 1);
    const Tap tap(e);
    // an equaliser at 0 dB passes the signal: only the way changes, over to the bus and back
    bus.effects.push_back(a::default_effect(a::dsp::EffectType::Eq, "flat"));
    (void)e.define_bus(bus);
    for (int i = 0; i < 12; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(e.stats().objects == 0);
    bus.effects.clear();
    (void)e.define_bus(bus);
    for (int i = 0; i < 12; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(e.stats().objects == 1);
    double least = 1, most = 0;
    for (const float v : tap.samples) { least = std::min(least, static_cast<double>(v)); most = std::max(most, static_cast<double>(v)); }
    std::printf("    the level over both changes: %.5f to %.5f, computed %.5f\n", least, most, 0.2 * kMinus3dB);
    JAGE_CHECK(std::fabs(least - 0.2 * kMinus3dB) < 0.002 && std::fabs(most - 0.2 * kMinus3dB) < 0.002);
    e.stop();
}

JAGE_TEST(objects, without_a_renderer_a_stereo_output_runs_the_head_model_and_a_wider_one_pans) {
    a::PlayOptions right;
    right.position = {1, 0, 0};
    {
        a::Engine& e = started(with_objects("none-of-that-name"));
        JAGE_CHECK(e.object_renderer().name.empty());
        const Tap tap(e);
        (void)e.play(constant(0.1f), looped(a::SpatialMode::ThreeD), right);
        e.frame(0.2);
        // a constant level passes the head's shadow: the far ear keeps 0.7 of it
        JAGE_CHECK(e.stats().objects == 0 && matches(tap.last(), {0.07, 0.1}, 1e-4, "the head model"));
    }
    a::Engine& e = started(with_objects("none-of-that-name", 8));
    const Tap tap(e);
    (void)e.play(constant(0.1f), looped(a::SpatialMode::ThreeD), right);
    e.frame(0.1);
    JAGE_CHECK(matches(tap.last(), {0, 0, 0, 0, 0, 0, 0, 0.1}, 1e-5, "7.1, a source at the right side's speaker"));
    e.stop();
}

JAGE_TEST(objects, the_callback_allocates_nothing_with_a_bed_objects_a_moving_head_and_a_fold) {
    a::register_device_backend("odd", &make_odd, false);
    g_odd = {2, 0, 3};
    a::EngineDesc d = with_objects("panning", 8);
    d.device = "odd";
    a::Engine& e = started(d);
    for (int i = 0; i < 6; ++i) {
        a::PlayOptions options;
        options.position = {static_cast<float>(i) - 2.5f, 0, -2};
        (void)e.play(constant(0.05f), looped(a::SpatialMode::ThreeD), options);
    }
    (void)e.play(clip_of(levels(8, 48000)), looped(a::SpatialMode::TwoD));
    e.frame(1.0 / 60);
    e.frame(1.0 / 60);
    g_odd_allocations = 0;
    for (int i = 0; i < 60; ++i) {
        const float half = 0.02f * static_cast<float>(i);
        e.set_head_pose({{0, std::sin(half), 0, std::cos(half)}, {}, false});
        g_odd.delivered = i < 30 ? 3 : 6;  // the fold is made again for another count
        e.frame(1.0 / 60);
    }
    std::printf("    %llu allocations in 60 callbacks: a 7.1 bed, 4 objects, 2 voices panned, a turning head, a fold to 3 and to 6 channels\n", static_cast<unsigned long long>(g_odd_allocations));
    JAGE_CHECK(e.stats().objects == 4 && e.stats().bed_parts == 8);
    if (jage::test_alloc::counts()) JAGE_CHECK(g_odd_allocations == 0);
    else std::printf("    %s: the allocation assertion skipped\n", jage::test_alloc::not_counted());
    e.stop();
    g_odd = {};
}

#if JAGE_OS_MACOS
JAGE_TEST(objects, the_macs_renderer_plays_an_object_on_its_own_side) {
    std::string error;
    const std::unique_ptr<a::ObjectRenderer> apple = a::open_object_renderer("apple", {48000, 2, true}, error);
    if (apple == nullptr) std::printf("    no renderer: %s\n", error.c_str());
    JAGE_CHECK(apple != nullptr);
    if (apple == nullptr) return;
    JAGE_CHECK(apple->info().output == "headphones" && !apple->info().external && apple->info().objects == a::kMaxObjects);
    std::vector<float> noise(512);
    std::uint32_t x = 1;
    const auto energy = [&](a::Vec3 at, int blocks) {
        double left = 0, right = 0;
        for (int b = 0; b < blocks; ++b) {
            for (float& s : noise) { x = x * 1664525u + 1013904223u; s = 0.2f * static_cast<float>(static_cast<std::int32_t>(x)) / 2147483648.0f; }
            a::ObjectBlock block;
            block.frames = 512;
            block.count = 1;
            block.samples[0] = noise.data();
            block.id[0] = 7;
            block.from[0] = block.to[0] = at;
            std::vector<float> out(1024, 0.0f);
            apple->render(block, out.data(), 2);
            if (b < blocks / 2) continue;  // the unit moves an object over some blocks
            for (std::size_t f = 0; f < 512; ++f) { left += static_cast<double>(out[f * 2]) * static_cast<double>(out[f * 2]); right += static_cast<double>(out[f * 2 + 1]) * static_cast<double>(out[f * 2 + 1]); }
        }
        return std::pair<double, double>{left, right};
    };
    const auto [ll, lr] = energy({-2, 0, 0}, 60);
    const auto [rl, rr] = energy({2, 0, 0}, 60);
    std::printf("    an object two metres to the left: energy %.3f left and %.3f right; to the right: %.3f and %.3f\n", ll, lr, rl, rr);
    JAGE_CHECK(lr > 0 && ll > 2 * lr && rl > 0 && rr > 2 * rl);
    // with no object the unit rings out and is silent
    double rest = 0;
    for (int b = 0; b < 40; ++b) {
        a::ObjectBlock none;
        none.frames = 512;
        std::vector<float> out(1024, 0.0f);
        apple->render(none, out.data(), 2);
        if (b >= 30) for (const float s : out) rest += static_cast<double>(s) * static_cast<double>(s);
    }
    JAGE_CHECK(rest == 0.0);
}
#endif

namespace {
double yaw_at(double seconds) { return kPi / 2 * std::sin(kPi * seconds / 2); }  // head_turn.json's own formula, positive to the left

a::HeadTrack session() {
    std::string text, error;
    a::HeadTrack track;
    JAGE_CHECK(p::read_text(std::string(JAGE_AUDIO_FIXTURES) + "/head_turn.json", text));
    const bool ok = a::HeadTrack::parse(text, track, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && track.samples.size() == 81);
    return track;
}

a::HeadPose turned(double degrees, bool in_listener = false) {
    const double half = degrees * kPi / 360;
    return {{0, static_cast<float>(std::sin(half)), 0, static_cast<float>(std::cos(half))}, {}, in_listener};
}
}  // namespace

JAGE_TEST(head_tracking, a_session_of_poses_turns_the_field_against_the_head) {
    const a::HeadTrack track = session();
    a::Engine& e = started(2);
    const Tap tap(e);
    a::PlayOptions ahead;
    ahead.position = {0, 0, -1};
    (void)e.play(constant(0.2f), looped(a::SpatialMode::ThreeD), ahead);
    double worst = 0, before = 0, leftmost = 1, rightmost = 1;
    for (int i = 0; i < 240; ++i) {
        // the pose of a frame is the gains' target at the end of the next one's sound
        const double t = i / 60.0;
        e.set_head_pose(track.at(t));
        e.frame(1.0 / 60);
        const std::vector<float> now = tap.last();
        if (i > 1) {
            const double angle = (std::sin(yaw_at(before)) + 1) * kPi / 4;  // turned to the left, what was ahead is at the right
            worst = std::max({worst, std::fabs(static_cast<double>(now[0]) / 0.2 - std::cos(angle)), std::fabs(static_cast<double>(now[1]) / 0.2 - std::sin(angle))});
            leftmost = std::min(leftmost, static_cast<double>(now[1]) / 0.2);
            rightmost = std::min(rightmost, static_cast<double>(now[0]) / 0.2);
        }
        before = t;
    }
    std::printf("    4 s of the session: the sides' gains at most %.4f from the computed ones; the quieter ear down to %.4f and %.4f\n", worst, leftmost, rightmost);
    JAGE_CHECK(worst < 0.005 && leftmost < 0.01 && rightmost < 0.01);
    JAGE_CHECK(e.head_tracked() && e.stats().head_tracked);
    e.clear_head_pose();
    e.frame(1.0 / 60);
    e.frame(1.0 / 60);
    JAGE_CHECK(!e.head_tracked() && matches(tap.last(), {0.2 * kMinus3dB, 0.2 * kMinus3dB}, 1e-5, "without a pose"));
    e.stop();
}

JAGE_TEST(head_tracking, a_beds_speakers_stand_still_while_the_head_turns) {
    a::Engine& e = started(8);
    e.set_head_pose(turned(30));
    auto tap = std::make_unique<Tap>(e);
    (void)e.play(clip_of(levels(8, 48000)), looped(a::SpatialMode::TwoD));
    e.frame(0.1);
    // 30 degrees to the left: the front left speaker is straight ahead, each other one 30 degrees further right, half way between two or on one
    const auto v = [](std::size_t c) { return static_cast<double>(level_of(c)); };
    const double h = kMinus3dB;
    JAGE_CHECK(matches(tap->last(), {h * v(6), v(2) + h * v(1), v(0), v(3), h * (v(4) + v(5)), h * (v(7) + v(5)), h * (v(6) + v(4)), h * (v(1) + v(7))}, 1e-5, "7.1, the head at 30 degrees"));
    tap.reset();
    // on stereo a head that looks ahead changes nothing, and one a quarter to the left has the centre at its right ear, at the fold's level
    a::Engine& two = started(2);
    const Tap pair(two);
    (void)two.play(clip_of(levels(6, 48000)), looped(a::SpatialMode::TwoD));
    two.frame(0.1);
    const std::vector<float> plain = pair.last();
    two.set_head_pose(turned(0));
    two.frame(0.05);
    two.frame(0.05);
    JAGE_CHECK(matches(pair.last(), {static_cast<double>(plain[0]), static_cast<double>(plain[1])}, 1e-6, "a head that looks ahead"));
    two.stop();
}

JAGE_TEST(head_tracking, a_listener_that_carries_the_pose_turns_the_beds_alone) {
    a::Engine& e = started(2);
    jage::assets::AudioClip centre = levels(6, 48000);
    for (std::size_t i = 0; i < centre.samples.size(); ++i) centre.samples[i] = i % 6 == 2 ? 0.1f : 0.0f;
    a::PlayOptions ahead;
    ahead.position = {0, 0, -1};
    const a::VoiceHandle voice = e.play(constant(0.1f), looped(a::SpatialMode::ThreeD), ahead);
    // a headset's camera is the listener already: a source keeps its place to it, the centre speaker does not
    e.set_head_pose(turned(90, true));
    const Tap tap(e);
    e.frame(0.05);
    e.frame(0.05);
    JAGE_CHECK(matches(tap.last(), {0.1 * kMinus3dB, 0.1 * kMinus3dB}, 1e-5, "the source"));
    e.stop(voice);
    (void)e.play(clip_of(centre), looped(a::SpatialMode::TwoD));
    for (int i = 0; i < 4; ++i) e.frame(0.05);
    JAGE_CHECK(matches(tap.last(), {0.0, 0.1}, 1e-5, "the centre speaker, a quarter to the right"));
    e.stop();
}

JAGE_TEST(head_tracking, a_moved_head_is_nearer_and_a_broken_pose_is_none) {
    a::Engine& e = started(2);
    const Tap tap(e);
    a::PlayOptions ahead;
    ahead.position = {0, 0, -4};
    (void)e.play(constant(0.2f), looped(a::SpatialMode::ThreeD), ahead);
    e.frame(0.05);
    JAGE_CHECK(matches(tap.last(), {0.05 * kMinus3dB, 0.05 * kMinus3dB}, 1e-5, "four metres"));
    e.set_head_pose({{}, {0, 0, -2}, false});
    e.frame(0.05);
    e.frame(0.05);
    JAGE_CHECK(matches(tap.last(), {0.1 * kMinus3dB, 0.1 * kMinus3dB}, 1e-5, "two metres"));
    JAGE_CHECK(e.listener().position.z == 0.0f);  // the listener stays as it was set
    const float nan = std::nanf("");
    e.set_head_pose({{nan, 0, 0, 1}, {nan, 0, 0}, false});
    e.frame(0.05);
    e.frame(0.05);
    JAGE_CHECK(matches(tap.last(), {0.05 * kMinus3dB, 0.05 * kMinus3dB}, 1e-5, "a pose that is no number"));
    e.stop();
}

JAGE_TEST(head_tracking, a_session_round_trips_and_a_broken_one_is_refused) {
    const a::HeadTrack track = session();
    a::HeadTrack back;
    std::string error;
    JAGE_CHECK(a::HeadTrack::parse(jage::core::json::write(track.json()), back, error) && back.samples.size() == track.samples.size());
    double worst = 0;
    for (int i = -10; i < 500; ++i) {
        const a::HeadPose x = track.at(i / 100.0), y = back.at(i / 100.0);
        worst = std::max(worst, std::fabs(static_cast<double>(x.rotation.y - y.rotation.y)));
        const double t = std::clamp(i / 100.0, 0.0, 4.0);
        worst = std::max(worst, std::fabs(static_cast<double>(x.rotation.y) - std::sin(yaw_at(t) / 2)));
    }
    std::printf("    between two poses the session is at most %.5f from its formula\n", worst);
    JAGE_CHECK(worst < 1e-3);
    for (const char* bad : {"", "[]", R"({"format": "other", "samples": [[0,0,0,0,1,0,0,0]]})", R"({"format": "jage-head-track", "samples": []})", R"({"format": "jage-head-track", "samples": [[0,0,0,0,1]]})",
                            R"({"format": "jage-head-track", "samples": [[1,0,0,0,1,0,0,0],[0,0,0,0,1,0,0,0]]})", R"({"format": "jage-head-track", "samples": [[0,"x",0,0,1,0,0,0]]})"}) {
        error.clear();
        JAGE_CHECK(!a::HeadTrack::parse(bad, back, error) && !error.empty() && back.samples.empty());
    }
}
