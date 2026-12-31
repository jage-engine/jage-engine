// A minute of the same cues through both mixes, using only generated PCM.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "director.hpp"
#include "jage/core/detmath.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace {
namespace a = jage::audio;
namespace p = jage::platform;
namespace dm = jage::core::detmath;
namespace j = jage::core::json;

constexpr std::size_t kRate = 48000;
constexpr double kTau = 6.283185307179586;
enum class Sound { Wind, Step, Speech, Shot, Blast };

a::ClipRef synth(Sound kind, int milliseconds) {
    std::uint32_t seed = 937;
    double low = 0, mid = 0, previous = 0;
    double phase = 0;
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.resize(static_cast<std::size_t>(milliseconds) * 48);
    for (std::size_t i = 0; i < pcm.samples.size(); ++i) {
        seed = 1664525u * seed + 1013904223u;
        const double noise = static_cast<double>(seed >> 8) / 8388608.0 - 1;
        low += (noise - low) * 0.008;
        mid += (noise - mid) * 0.15;
        const double t = static_cast<double>(i) / kRate;
        const double left = static_cast<double>(pcm.samples.size() - i) / kRate;
        double sample = 0;
        switch (kind) {
            case Sound::Wind:
                sample = (low * 0.42 + mid * 0.045) * (0.7 + 0.22 * dm::sin(1.7 * t) + 0.08 * dm::sin(4.5 * t));
                break;
            case Sound::Step: {
                const double toe = std::max(0.0, t - 0.09);
                sample = (0.17 * dm::sin(kTau * (98 - 75 * t) * t) + 0.16 * mid) * dm::exp(-27 * t)
                       + 0.12 * mid * std::min(1.0, 1000 * toe) * dm::exp(-22 * toe);
                break;
            }
            case Sound::Speech: {
                // "Oh no": two rounded vowels joined by a voiced nasal, with falling pitch.
                const bool nasal = t > 0.34 && t < 0.54;
                const double u = t < 0.54 ? t : t - 0.54;
                const double pitch = t < 0.54 ? 132 + 24 * dm::sin(7 * t) : 152 - 96 * u;
                phase += pitch / kRate;
                phase -= std::floor(phase);
                const double f1 = nasal ? 260 : 530 - 230 * u;
                const double f2 = nasal ? 1650 : 1020 - 480 * u;
                const auto formant = [phase, pitch](double hz, double width) {
                    const double time = phase / pitch;
                    return dm::sin(kTau * hz * time) * dm::exp(-width * time);
                };
                const double voice = 0.55 * dm::sin(kTau * phase) + formant(f1, 420) + (nasal ? 0.12 : 0.52) * formant(f2, 550) + 0.15 * formant(2600, 800);
                const double envelope = nasal ? 0.36 : 0.38 + 0.62 * dm::sin(7 * u);
                sample = 0.16 * voice * envelope * std::min({1.0, 25 * t, 10 * left});
                break;
            }
            case Sound::Shot:
                sample = (noise - previous * 0.45) * 0.46 * dm::exp(-150 * t)
                       + (0.32 * dm::sin(kTau * (172 - 360 * t) * t) + 0.6 * mid) * dm::exp(-26 * t);
                break;
            case Sound::Blast:
                sample = (0.68 * noise + 0.42 * mid) * dm::exp(-35 * t)
                       + 0.54 * dm::sin(kTau * (39 * t + 6 * (1 - dm::exp(-9 * t)))) * dm::exp(-4 * t)
                       + (2.8 * low + 0.24 * mid) * dm::exp(-1.9 * t);
                break;
        }
        previous = noise;
        sample *= std::min({1.0, 2500 * t, 80 * left});
        pcm.samples[i] = static_cast<float>(std::clamp(sample, -0.95, 0.95));
    }
    std::string error;
    auto clip = a::make_clip(pcm, a::ClipFormat::Float32, "generated", error);
    JAGE_CHECK(clip != nullptr);
    return clip;
}

struct Render {
    a::Engine e;
    std::string error;
    bool tagged;
    explicit Render(bool enabled, bool tags = true) : tagged(tags) {
        a::EngineDesc desc;
        desc.device = "offline";
        JAGE_CHECK(e.start(desc, error));
        j::Value doc(j::Object{});
        j::Value speech(j::Object{{"id", "speech"}});
        if (tags) {
            speech.set("bypass_window", true);
            doc.set("loudness_window", j::Object{{"enabled", enabled}, {"height_db", 40}, {"rise", 0}, {"fall", 1}});
        }
        doc.set("buses", j::Array{speech});
        JAGE_CHECK(e.load_mixer(doc, error));
    }
    a::GroupId group(const char* id, const a::ClipRef& clip, int db, bool loop = false, float pan = 0, std::string_view bus = {}) {
        j::Value doc(j::Object{{"id", id}, {"loop", loop}, {"bus", bus}, {"spatial", "TwoD"}, {"stereo_pan", static_cast<double>(pan)}});
        if (tagged) doc.set("loudness_db", db);
        a::SoundGroupDesc g;
        JAGE_CHECK(a::group_from_json(doc, {}, {}, g, error));
        g.voice_limit = 512;
        g.variations.push_back({clip});
        return e.define_group(g);
    }
};

struct Cues {
    a::ClipRef wind = synth(Sound::Wind, 7000), step = synth(Sound::Step, 280), speech = synth(Sound::Speech, 950);
    a::ClipRef shot = synth(Sound::Shot, 450), blast = synth(Sound::Blast, 3000);
};

jage::assets::AudioClip minute(const Cues& c, bool enabled, bool tagged) {
    Render r(enabled, tagged);
    auto& e = r.e;
    const auto wind = r.group("wind", c.wind, 30, true, -0.25f);
    const auto step = r.group("step", c.step, 45, false, 0.2f);
    const auto speech = r.group("speech", c.speech, 60, false, 0, "speech");
    const auto shot = r.group("shot", c.shot, 110, false, -0.4f);
    const auto blast = r.group("blast", c.blast, 120);
    jage::assets::AudioClip pcm;
    pcm.samples.reserve(60 * 2 * kRate);
    std::uint32_t rate = 0, channels = 0;
    JAGE_CHECK(e.start_tap([&](std::span<const float> samples) { pcm.samples.insert(pcm.samples.end(), samples.begin(), samples.end()); },
                           rate, channels, r.error));
    JAGE_CHECK(rate == kRate && channels == 2);
    pcm.sample_rate = 48000;
    pcm.channels = 2;
    const auto bed = e.play(wind);
    for (int f = 0; f < 3600; ++f) {
        if (f >= 240 && f < 3300 && f % 30 == 0) (void)e.play(step);
        if (f == 600 || f == 1200 || f == 2082 || f == 2820) (void)e.play(speech);
        if (f == 900 || f == 936 || f == 1230 || f == 1680 || f == 1710 || f == 2760) (void)e.play(shot);
        if (f == 2100) (void)e.play(blast);
        e.frame(1.0 / 60);
        if (f == 2160) JAGE_CHECK(e.voice(bed).real != enabled);
        if (f == 3000) JAGE_CHECK(e.voice(bed).real);
    }
    e.stop_tap();
    JAGE_CHECK(pcm.samples.size() == 60 * 2 * kRate && e.stats().dropped_commands == 0);
    return pcm;
}

double dbfs(double x) { return x > 0 ? 6.020599913279624 * dm::log2(x) : -160; }
double levels(const jage::assets::AudioClip& pcm, const char* mode) {
    double sum = 0, peak = 0, second = 0, high = 0;
    for (std::size_t i = 0; i < pcm.samples.size(); ++i) {
        const double x = static_cast<double>(pcm.samples[i]);
        if (!std::isfinite(x) || std::abs(x) > 1) { JAGE_CHECK(false); return 0; }
        sum += x * x;
        second += x * x;
        high = std::max(high, std::abs(x));
        peak = std::max(peak, high);
        if ((i + 1) % (2 * kRate) == 0) {
            std::printf("    %s second %zu rms_dbfs %.3f peak_dbfs %.3f\n", mode, i / (2 * kRate), dbfs(std::sqrt(second / (2 * kRate))), dbfs(high));
            second = high = 0;
        }
    }
    std::printf("    %s 60s rms_dbfs %.3f peak_dbfs %.3f peak %.8f\n", mode, dbfs(std::sqrt(sum / static_cast<double>(pcm.samples.size()))), dbfs(peak), peak);
    return sum;
}
}

JAGE_TEST(loudness_scene, one_minute_of_wind_steps_speech_shots_and_a_blast) {
    const Cues cues;
    const auto off = minute(cues, false, true);
    {
        const auto plain = minute(cues, false, false);
        JAGE_CHECK(!off.samples.empty() && plain.samples.size() == off.samples.size() &&
                   std::memcmp(plain.samples.data(), off.samples.data(), off.samples.size() * sizeof(float)) == 0);
    }
    const auto on = minute(cues, true, true);
    const double full = levels(off, "off");
    const double windowed = levels(on, "on");
    JAGE_CHECK(windowed > 0 && windowed < full);
    std::string folder;
    if (p::get_env("JAGE_LOUDNESS_OUT", folder) && !folder.empty()) {
        JAGE_CHECK(p::write_file(p::join(folder, "window-off.wav"), jage::assets::encode_wav(off, 32)));
        JAGE_CHECK(p::write_file(p::join(folder, "window-on.wav"), jage::assets::encode_wav(on, 32)));
    }
}

JAGE_TEST(loudness_bench, voices_mixed_and_director_cost_with_the_window_off_and_on) {
    const auto clip = synth(Sound::Wind, 1000);
    for (int count : {128, 512}) {
        for (bool enabled : {false, true}) {
            Render r(enabled);
            auto& e = r.e;
            e.set_real_voices(count);
            e.set_max_voices(count);
            const auto peak = r.group("peak", clip, 100, true);
            const auto low = r.group("low", clip, 30, true);
            a::PlayOptions opts;
            opts.volume_scale = 0.01f;
            for (int i = 0; i < count; ++i) {
                opts.start_time = static_cast<double>(i) / count;
                JAGE_CHECK(e.play(i % 4 == 0 ? peak : low, opts).valid());
            }
            for (int i = 0; i < 30; ++i) e.frame(1.0 / 60);
            std::array<std::int64_t, 180> times{};
            for (auto& ns : times) {
                const auto before = e.impl().mixer->mix_total_ns.load();
                const auto t = p::monotonic_ns();
                e.frame(1.0 / 60);
                ns = p::monotonic_ns() - t - (e.impl().mixer->mix_total_ns.load() - before);
            }
            std::sort(times.begin(), times.end());
            const auto stats = e.stats();
            std::printf("    %d %s mixed %d director_median_us %.3f p99_us %.3f\n", count, enabled ? "on" : "off", stats.real,
                        static_cast<double>(times[times.size() / 2]) / 1000, static_cast<double>(times[times.size() * 99 / 100]) / 1000);
            JAGE_CHECK(stats.voices == count && stats.real == (enabled ? count / 4 : std::min(count, static_cast<int>(a::kMaxSlots))));
            JAGE_CHECK(stats.dropped_commands == 0);
        }
    }
}
