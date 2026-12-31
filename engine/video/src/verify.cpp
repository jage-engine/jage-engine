#include "jage/video/video.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include <algorithm>
#include <cmath>

namespace jage::video {
using namespace jage;
namespace {
int number(const Frame& f, std::size_t width) {
    int value = 0;
    for (unsigned i = 0; i < 16; ++i)
        if (f.rgba[4 * ((2 * i + 1) * width / 32)] > 128) value |= 1 << i;
    return value;
}
}
core::TimingMeasure verify(const std::string& path, Verify how) {
    const bool headless = how != Verify::Device;
    const int from = how == Verify::Suite ? 45 : 0;  // seconds, at a tone
    const std::size_t pictures = static_cast<std::size_t>(60 - from) * 30;
    std::uint32_t rate = 0, channels = 0;
    std::uint64_t output = 0, origin = 0, last_pulse = 0;
    unsigned pulses = 0;
    audio::Engine mixer;
    audio::EngineDesc desc;
    if (headless) desc.device = "null";
    std::string error;
    if (!mixer.start(desc, error)) return {false, error};
    if (!headless && mixer.device_info().backend == "null") return {false, "no native audio output"};
    auto listen = [&](std::span<const float> samples) {
        for (std::size_t i = 0; i < samples.size(); i += channels, ++output) {
            if (std::abs(samples[i]) <= 0.05f || (pulses && output - last_pulse < rate / 2)) continue;
            if (!pulses) origin = output;
            last_pulse = output;
            ++pulses;
        }
    };
    Player player(mixer);
    Options options;
    options.loop = true;
    if (from > 0) options.volume = 0;
    if (!player.play(path, options)) return {false, player.error()};
    Frame frame;
    const auto wait = [&] {
        const auto end = platform::monotonic_ns() + 30'000'000'000LL;
        while (!player.update(0, frame)) {
            if (player.stats().finished || platform::monotonic_ns() > end) return false;
            platform::sleep_ns(1000000);
        }
        return true;
    };
    if (from > 0) {
        if (!wait() || !player.seek(from)) return {false, "no picture to seek from " + player.error()};
        player.volume(1);
    }
    if (!mixer.start_tap(listen, rate, channels, error)) return {false, error};
    std::vector<double> offsets;
    double peak = 0, seam = 0;
    auto last = platform::monotonic_ns(), previous = last;
    const auto deadline = last + 85'000'000'000LL;
    int prior = from * 30 - 1;
    while (last < deadline && !player.stats().finished) {
        if (!headless) {
            std::vector<platform::Event> events;
            (void)platform::poll_events(events);
            for (const auto& event : events)
                if (event.type == platform::EventType::Quit) return {false, "interrupted"};
        }
        const auto now = platform::monotonic_ns();
        const double dt = static_cast<double>(now - last) * 1e-9;
        last = now;
        mixer.frame(dt);
        const auto start = platform::thread_cpu_ns();
        const bool changed = player.update(dt, frame);
        peak = std::max(peak, static_cast<double>(platform::thread_cpu_ns() - start) * 1e-6);
        if (!changed) { platform::sleep_ns(1000000); continue; }
        if (player.info().width != 1920 || player.info().height != 1080) return {false, "unexpected size"};
        const int n = number(frame, 1920);
        if (frame.wrap) {
            if (n != 0 || prior != 1799) return {false, "missing picture at loop"};
            seam = static_cast<double>(now - previous) * 1e-6;
            break;
        }
        if (n <= prior || n >= 1800) return {false, "bad picture number"};
        prior = n;
        previous = now;
        if (pulses) {
            const double seconds = static_cast<double>(output - origin) / rate;
            offsets.push_back(1000 * std::abs(n / 30.0 - from - seconds));
        }
    }
    mixer.stop_tap();
    if (offsets.empty() || !frame.wrap || !player.error().empty()) return {false, "incomplete playback " + player.error()};
    std::sort(offsets.begin(), offsets.end());
    const double p95 = offsets[(offsets.size()*95-1)/100];
    const auto drops = player.stats().dropped;
    const auto before = platform::monotonic_ns();
    if (!player.seek(30.5)) return {false, "seek refused"};
    if (!wait()) return {false, "seek timed out"};
    if (number(frame, 1920) != 915) return {false, "missed seek target"};
    const double seek = static_cast<double>(platform::monotonic_ns() - before) * 1e-6;
    // 30 pictures lie between two sync points
    const auto& stats = player.stats();
    const bool landed = how == Verify::Suite ? stats.seek_pictures <= 30 && stats.seek_cpu_ms <= 250 : seek <= 250;
    const auto tones = static_cast<unsigned>(60 - from);
    return {pulses >= tones && pulses <= tones + 1 && offsets.size() + 19 >= pictures && drops <= pictures / 100 && p95 <= 40 && peak <= 1 && seam <= 1000.0/30 && landed,
        mixer.device_info().backend + ", " + std::to_string(pulses) + " pulses, " + std::to_string(offsets.size()) + " offsets, p95 " + std::to_string(p95) +
        " ms, dropped " + std::to_string(drops) + ", peak " + std::to_string(peak) + " ms, loop " + std::to_string(seam) +
        " ms, seek " + std::to_string(seek) + " ms (" + std::to_string(stats.seek_pictures) + " pictures, " + std::to_string(stats.seek_cpu_ms) + " ms CPU)"};
}
}  // namespace jage::video
