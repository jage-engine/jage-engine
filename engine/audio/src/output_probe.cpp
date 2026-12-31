#include <cmath>
#include <cstdio>

#include "jage/audio/audio.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::audio {

bool output_probe(std::string_view backend) {
    const std::int64_t deadline = platform::monotonic_ns() + 10'000'000'000;
    const auto pump = [&] {
        std::vector<platform::Event> events;
        (void)platform::poll_events(events);
        for (const platform::Event& event : events) if (event.type == platform::EventType::Quit) return false;
        return platform::monotonic_ns() < deadline;
    };
    while (platform::application_suspended()) {
        if (!pump()) { core::emit(core::Severity::Error, "audio", "output probe: activity did not resume"); return false; }
        platform::sleep_ns(10'000'000);
    }
    Engine& e = engine();
    EngineDesc desc;
    desc.device = backend;
    std::string error;
    if (!e.start(desc, error)) { core::emit(core::Severity::Error, "audio", "output probe: " + error); return false; }
    assets::AudioClip pcm;
    pcm.sample_rate = e.device_info().rate;
    pcm.channels = 1;
    pcm.samples.resize(static_cast<std::size_t>(pcm.sample_rate) * 2);
    for (std::size_t f = 0; f < pcm.samples.size(); ++f) pcm.samples[f] = 0.2f * static_cast<float>(std::sin(2 * 3.14159265358979 * 440 * static_cast<double>(f) / pcm.sample_rate));
    const ClipRef clip = make_clip(pcm, ClipFormat::Float32, "440 Hz output probe", error);
    if (clip == nullptr) { e.stop(); core::emit(core::Severity::Error, "audio", error); return false; }
    PlaybackParams params;
    params.spatial = SpatialMode::TwoD;
    const VoiceHandle voice = e.play(clip, params);
    bool ok = voice.valid();
    while (ok && e.active(voice)) {
        ok = pump();
        e.frame(0.01);
        platform::sleep_ns(10'000'000);
    }
    const std::int64_t drain_until = platform::monotonic_ns() + static_cast<std::int64_t>(e.device_info().output_latency() * 1e9) + 50'000'000;
    while (ok && platform::monotonic_ns() < drain_until) {
        ok = pump();
        e.frame(0.01);
        platform::sleep_ns(10'000'000);
    }
    const Stats stats = e.stats();
    const bool measured = stats.measured_output_latency >= 0;
    ok = ok && stats.device_alive && (backend.empty() ? stats.backend != "null" : stats.backend == backend) && (stats.backend != "aaudio" || measured);
    char line[384];
    std::snprintf(line, sizeof line, "output probe: 440 Hz, 2 s, device %s, burst %u frames, output latency %.3f ms, measured latency %.3f ms, underruns %llu, %s",
                  stats.backend.c_str(), stats.frames_per_burst, stats.output_latency * 1000, measured ? stats.measured_output_latency * 1000 : -1.0,
                  static_cast<unsigned long long>(stats.underruns), ok ? "complete" : "failed");
    core::emit(ok ? core::Severity::Info : core::Severity::Error, "audio", line);
    e.stop();
    return ok;
}

}  // namespace jage::audio
