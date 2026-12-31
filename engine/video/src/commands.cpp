#include "jage/video/video.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/time.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace jage::video {
namespace {
using namespace jage;
int failed(const std::string& error) {
    core::emit(core::Severity::Error, "video", error);
    return 1;
}
bool positive(std::string_view text, double& out) {
    if (text.empty() || text.size() > 12) return false;
    double divisor = 0;
    out = 0;
    for (char c : text) {
        if (c == '.' && divisor == 0) { divisor = 1; continue; }
        if (c < '0' || c > '9') return false;
        out = out * 10 + (c - '0');
        divisor *= 10;
    }
    out /= std::max(1.0, divisor);
    return out > 0 && out <= 1200;
}
int command(std::span<const std::string_view> args) {
    if (args.size() < 2) return 2;
    const std::string path(args[1]);
    std::string error;
    if (args[0] == "verify" && args.size() == 2) {
        const auto result = verify(path, Verify::Host);
        if (!result.held) return failed(result.figures);
        std::printf("%s\n", result.figures.c_str());
        return 0;
    }
    if (args[0] == "probe" && args.size() == 2) {
        auto decoder = platform_decoder();
        Info info;
        assets::AudioClip pcm;
        Frame first;
        if (!decoder || !decoder->open(path, info, pcm, error) || !decoder->read(first, error)) return failed(error.empty() ? "no video frame" : error);
        std::printf("{\"width\":%u,\"height\":%u,\"fps\":%.6f,\"duration\":%.6f,\"audio\":%s}\n",
                    info.width, info.height, info.fps, info.duration, info.sound ? "true" : "false");
        return 0;
    }
    if (args[0] != "play") return 2;
    Options options;
    bool headless = false, report = false;
    double seconds = 0, seek = 0;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const auto key = args[i];
        if (key == "--loop") options.loop = true;
        else if (key == "--headless") headless = true;
        else if (key == "--report") report = true;
        else if (key == "--seconds" || key == "--seek") {
            if (++i == args.size() || !positive(args[i], key == "--seconds" ? seconds : seek)) return 2;
        } else return 2;
    }
    if (options.loop && seconds == 0) return 2;
    audio::Engine mixer;
    audio::EngineDesc desc;
    if (headless) desc.device = "null";
    if (!mixer.start(desc, error)) return failed(error);
    Player player(mixer);
    if (!player.play(path, options)) return failed(player.error());
    Frame frame;
    std::vector<double> offsets;
    const auto begin = platform::monotonic_ns();
    auto last = begin, previous = begin, seeking = begin;
    double worst = 0, seek_ms = 0, loop_gap = 0;
    bool jumped = false;
    while (!player.stats().finished) {
        const auto now = platform::monotonic_ns();
        if (now - begin > 1230LL * 1000000000 || (offsets.empty() && now - seeking > 30000000000LL)) return failed("video timed out");
        mixer.frame(static_cast<double>(now - last) * 1e-9);
        const auto cpu = platform::thread_cpu_ns();
        const bool changed = player.update(static_cast<double>(now - last) * 1e-9, frame);
        worst = std::max(worst, static_cast<double>(platform::thread_cpu_ns() - cpu) * 1e-6);
        last = now;
        if (changed) {
            if (seek > 0 && !jumped) {
                if (seek >= player.info().duration || !player.seek(seek)) return failed("seek outside video");
                jumped = true;
                seeking = now;
                continue;
            }
            if (jumped && offsets.empty()) seek_ms = static_cast<double>(now - seeking) * 1e-6;
            if (frame.wrap && !offsets.empty()) {
                loop_gap = std::max(loop_gap, static_cast<double>(now - previous) * 1e-6);
            }
            previous = now;
            offsets.push_back(std::abs(player.stats().offset_ms));
        }
        const double elapsed = player.stats().clock + static_cast<double>(player.stats().loops) * player.info().duration - seek;
        if (seconds > 0 && elapsed >= seconds) break;
        platform::sleep_ns(1000000);
    }
    if (!player.error().empty() || offsets.empty()) return failed(player.error().empty() ? "no video frames" : player.error());
    std::sort(offsets.begin(), offsets.end());
    if (report) std::printf("{\"frames\":%zu,\"dropped\":%llu,\"offset_p95_ms\":%.4f,\"seek_ms\":%.4f,\"loops\":%llu,\"loop_gap_ms\":%.4f,\"main_max_ms\":%.4f}\n",
        offsets.size(), static_cast<unsigned long long>(player.stats().dropped), offsets[(offsets.size()*95-1)/100],
        seek_ms, static_cast<unsigned long long>(player.stats().loops), loop_gap, worst);
    return 0;
}
}
}  // namespace jage::video
JAGE_COMMAND("video", "video", "Probe a movie or play through the mixer and measure presentation against its output clock",
             "probe <file> | verify <file> | play <file> [--headless] [--seconds S] [--seek S] [--loop] [--report]", &jage::video::command, None,
             {.values = "seconds seek", .flags = "headless loop report", .first = 1});
