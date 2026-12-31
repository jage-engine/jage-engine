#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "director.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::audio;
namespace p = jage::platform;

namespace {

template<class Ready>
bool until(Ready ready) {
    const jage::test::HangDeadline deadline(5);
    while (!ready()) {
        if (!deadline.open()) return false;
        p::sleep_ns(500'000);
    }
    return true;
}

struct Warnings {
    std::atomic<int> count{0};
    void* previous = nullptr;
    jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&previous);
    Warnings() {
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* context) {
            auto& w = *static_cast<Warnings*>(context);
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "audio" && d.message.find("procedural audio stream") != std::string_view::npos)
                ++w.count;
            if (w.sink) w.sink(d, w.previous);
        }, this);
    }
    ~Warnings() { jage::core::set_diagnostic_sink(sink, previous); }
};

struct Gate {
    std::atomic<std::uint64_t> limit{0};
    std::atomic<bool> entered{false}, returned{false}, expired{false};
    std::atomic<unsigned> calls{0};

    void fill(std::span<float> samples, std::uint64_t first) {
        ++calls;
        if (first >= limit.load()) {
            entered.store(true);
            if (!until([&] { return first < limit.load(); })) expired.store(true);
            returned.store(true);
        }
        std::fill(samples.begin(), samples.end(), 0.25f);
    }
};

}  // namespace

JAGE_TEST(procedural, a_worker_feeds_a_sine_through_a_bus_on_the_null_device) {
    const jage::jobs::ScopedStart jobs(3);
    const auto run = [] {
        std::vector<float> capture;
        a::Engine e;
        a::EngineDesc desc;
        desc.device = "null";
        std::string error;
        if (!e.start(desc, error)) { JAGE_CHECK(false); return jage::test::TimingMeasure{false, error}; }
        a::BusDesc bus;
        bus.id = "tone";
        bus.volume = 0.5f;
        JAGE_CHECK(e.define_bus(bus) != 0);
        std::uint32_t rate = 0, channels = 0;
        JAGE_CHECK(e.start_tap([&](std::span<const float> pcm) { capture.insert(capture.end(), pcm.begin(), pcm.end()); }, rate, channels, error));
        JAGE_CHECK(rate == 48000 && channels == 2 && e.device_info().backend == "null");
        const auto caller = p::current_thread_id();
        auto worker = std::make_shared<std::atomic<bool>>(true);
        const auto fill = [caller, worker](std::span<float> pcm, std::uint64_t first, std::uint32_t hz) {
            if (p::current_thread_id() == caller || pcm.size() != 512 || hz != 48000) worker->store(false);
            for (std::size_t i = 0; i < pcm.size() / 2; ++i) {
                const double t = static_cast<double>(first + i) / hz;
                pcm[2 * i] = 0.25f * static_cast<float>(std::sin(2 * 3.141592653589793 * 440 * t));
                pcm[2 * i + 1] = -0.125f;
            }
        };
        JAGE_CHECK(!e.play_stream({}, 2).valid() && !e.play_stream(fill, 3).valid() && !e.play_stream(fill, 2, "absent").valid());
        const auto voice = e.play_stream(fill, 2, bus.id);
        JAGE_CHECK(voice.valid());
        constexpr std::size_t frames = 8192;
        std::size_t start = 0;
        const bool got = until([&] {
            e.frame(0);
            while (start + 1 < capture.size() && capture[start + 1] == 0) start += 2;
            return capture.size() >= start + frames * 2;
        });
        e.stop_tap();
        const auto latency = e.last_start_latency_ns();
        const auto missed = e.stream_underruns(voice);
        e.stop(voice);
        JAGE_CHECK(got && worker->load());
        double worst = 0;
        if (got && missed == 0) {
            for (std::size_t i = 0; i < frames; ++i) {
                const double reference = 0.125 * std::sin(2 * 3.141592653589793 * 440 * static_cast<double>(i) / 48000);
                worst = std::max(worst, std::fabs(static_cast<double>(capture[start + 2 * i]) - reference));
                worst = std::max(worst, std::fabs(static_cast<double>(capture[start + 2 * i + 1]) + 0.0625));
            }
            JAGE_CHECK(worst < 1e-5);
        }
        const double ms = static_cast<double>(latency) / 1e6;
        std::printf("    null 48000 Hz, 256 frame period, play to output %.3f ms, %zu frames, max error %.8f, %llu gaps\n",
                    ms, frames, worst, static_cast<unsigned long long>(missed));
        return jage::test::TimingMeasure{got && missed == 0 && latency > 0 && ms < 64, std::to_string(ms) + " ms, gaps " + std::to_string(missed)};
    };
    jage::test::timing_holds("audio.procedural null", "first output under 64 ms and no gaps", run);
}

JAGE_TEST(procedural, a_dry_ring_fades_both_ways_and_reports_only_once) {
    const jage::jobs::ScopedStart jobs(3);
    Warnings warnings;
    a::Engine e;
    a::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    if (!e.start(desc, error)) { JAGE_CHECK(false); return; }
    e.frame(0.01);
    auto gate = std::make_shared<Gate>();
    gate->limit = 2048;
    const auto voice = e.play_stream([gate](std::span<float> pcm, std::uint64_t first, std::uint32_t) { gate->fill(pcm, first); }, 1);
    if (!voice.valid()) { JAGE_CHECK(false); return; }
    auto& m = e.impl();
    const auto ring = m.pool[voice.index].clip->live;
    JAGE_CHECK(until([&] { return ring->written.load() == 2048; }));
    std::vector<float> out(2 * 3072);
    const auto drain = [&] {
        jage::test_alloc::start();
        m.mixer->render(out.data(), 3072, 0);
        const auto allocations = jage::test_alloc::stop().thread_count;
        if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
        JAGE_CHECK(out[1024] == 0.25f && out.back() == 0);
        float largest = 0;
        for (std::size_t i = 2; i < out.size(); ++i) largest = std::max(largest, std::fabs(out[i] - out[i - 2]));
        JAGE_CHECK(largest <= 0.25f / a::kStopFade + 1e-6f);
    };
    drain();
    JAGE_CHECK(warnings.count.load() == 0 && e.stream_underruns(voice) == 1);
    JAGE_CHECK(until([&] { return gate->entered.load(); }));
    e.frame(0.02);
    e.frame(0.02);
    JAGE_CHECK(warnings.count.load() == 1 && e.stats().stream_underruns == 1);
    gate->limit = 4096;
    JAGE_CHECK(until([&] { return ring->written.load() == 4096; }));
    drain();
    JAGE_CHECK(out[0] > 0 && out[0] <= 0.25f / a::kStopFade);
    e.frame(0);
    JAGE_CHECK(e.stream_underruns(voice) == 2 && e.stats().stream_underruns == 2 && warnings.count.load() == 1);
    e.stop(voice);
    gate->limit = UINT64_MAX;
    JAGE_CHECK(!gate->expired.load());
}

JAGE_TEST(procedural, stopping_during_a_callback_does_not_wait_or_publish_to_a_new_voice) {
    const jage::jobs::ScopedStart jobs(3);
    a::Engine e;
    a::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    if (!e.start(desc, error)) { JAGE_CHECK(false); return; }
    auto gate = std::make_shared<Gate>();
    const auto old = e.play_stream([gate](std::span<float> pcm, std::uint64_t first, std::uint32_t) { gate->fill(pcm, first); });
    if (!old.valid()) { JAGE_CHECK(false); return; }
    const auto ring = e.impl().pool[old.index].clip->live;
    JAGE_CHECK(until([&] { return gate->entered.load(); }));
    std::vector<float> silence(2 * 3072);
    e.impl().mixer->render(silence.data(), 3072, 0);
    JAGE_CHECK(e.stream_underruns(old) == 1 && std::ranges::all_of(silence, [](float x) { return x == 0; }));
    e.stop(old);
    JAGE_CHECK(!e.active(old) && !gate->returned.load());
    const auto next = e.play_stream([](std::span<float> samples, std::uint64_t, std::uint32_t) { std::fill(samples.begin(), samples.end(), -0.125f); });
    JAGE_CHECK(next.valid() && next.index == old.index && next.generation != old.generation);
    gate->limit = UINT64_MAX;
    JAGE_CHECK(until([&] { return gate->returned.load() && gate.use_count() == 1; }));
    JAGE_CHECK(!gate->expired.load() && gate->calls.load() == 1 && ring->written.load() == 0);
    if (!next.valid()) return;
    JAGE_CHECK(until([&] { return e.impl().pool[next.index].clip->live->written.load() == 2048; }));
    float out[128]{};
    e.impl().mixer->render(out, 64, 0);
    JAGE_CHECK(out[0] == -0.125f && e.stream_underruns(old) == 0);
    e.stop_all();
}
