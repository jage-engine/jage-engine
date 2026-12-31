// Effect chains' effects (manual 30, "Effect chains"): each against a reference computed here, the channels of a 7.1 bus, ramps, allocations.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

#include "jage/audio/effects.hpp"
#include "jage/audio/fft.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace d = jage::audio::dsp;

namespace {
constexpr double kRate = 48000;
constexpr float kRateF = 48000;

double sq(float v) {
    const double x = static_cast<double>(v);
    return x * x;
}
constexpr double kPi = 3.14159265358979323846;

std::vector<float> sine(std::uint32_t frames, std::uint32_t channels, std::uint32_t channel, double hz, double amp, std::uint32_t from = 0) {
    std::vector<float> b(static_cast<std::size_t>(frames) * channels, 0.0f);
    for (std::uint32_t f = 0; f < frames; ++f)
        b[static_cast<std::size_t>(f) * channels + channel] = static_cast<float>(amp * std::sin(2 * kPi * hz * (f + from) / kRate));
    return b;
}

double rms(const std::vector<float>& b, std::uint32_t channels, std::uint32_t channel, std::uint32_t from, std::uint32_t to) {
    double s = 0;
    for (std::uint32_t f = from; f < to; ++f) s += sq(b[static_cast<std::size_t>(f) * channels + channel]);
    return std::sqrt(s / (to - from));
}

double db(double v) { return 20 * std::log10(std::max(v, 1e-30)); }

template <class E>
void run(E& e, std::vector<float>& b, std::uint32_t channels, std::uint32_t block = 256) {
    const std::uint32_t frames = static_cast<std::uint32_t>(b.size() / channels);
    for (std::uint32_t f = 0; f < frames; f += block) e.process(b.data() + static_cast<std::size_t>(f) * channels, std::min(block, frames - f), channels);
}

// |H(e^jw)| of one cookbook section, from the formulas in double.
double cookbook_magnitude(int type, double f0, double gain_db, double q, double f) {
    const double w0 = 2 * kPi * f0 / kRate, cw = std::cos(w0), sw = std::sin(w0), a = std::pow(10.0, gain_db / 40), alpha = sw / (2 * q);
    const double sa = 2 * std::sqrt(a) * alpha;
    double b0, b1, b2, a0, a1, a2;
    if (type == 0) {
        b0 = 1 + alpha * a; b1 = -2 * cw; b2 = 1 - alpha * a; a0 = 1 + alpha / a; a1 = -2 * cw; a2 = 1 - alpha / a;
    } else if (type == 1) {
        b0 = a * ((a + 1) - (a - 1) * cw + sa); b1 = 2 * a * ((a - 1) - (a + 1) * cw); b2 = a * ((a + 1) - (a - 1) * cw - sa);
        a0 = (a + 1) + (a - 1) * cw + sa; a1 = -2 * ((a - 1) + (a + 1) * cw); a2 = (a + 1) + (a - 1) * cw - sa;
    } else {
        b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = (1 + cw) / 2; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha;
    }
    const double w = 2 * kPi * f / kRate;
    const double nr = b0 + b1 * std::cos(w) + b2 * std::cos(2 * w), ni = -b1 * std::sin(w) - b2 * std::sin(2 * w);
    const double dr = a0 + a1 * std::cos(w) + a2 * std::cos(2 * w), di = -a1 * std::sin(w) - a2 * std::sin(2 * w);
    return std::sqrt((nr * nr + ni * ni) / (dr * dr + di * di));
}

double compressor_curve(double x, double t, double r, double w) {
    if (2 * (x - t) < -w) return x;
    if (2 * std::fabs(x - t) <= w) return x + (1 / r - 1) * (x - t + w / 2) * (x - t + w / 2) / (2 * w);
    return t + (x - t) / r;
}

// Energy below 14.94 kHz over all energy in an 8192-point spectrum of a tone on bin 2560 (15 kHz at 48 kHz).
double alias_share(const std::vector<float>& x) {
    jage::audio::fft::Real t(8192);
    std::vector<float> re(4097), im(4097);
    t.forward(x.data(), re.data(), im.data());
    double below = 0, all = 0;
    for (std::uint32_t k = 1; k < 4097; ++k) {
        const double e = sq(re[k]) + sq(im[k]);
        all += e;
        if (k < 2550) below += e;
    }
    return below / all;
}
}  // namespace

// Acceptance: the EQ's magnitude at three frequencies is the cookbook's.
JAGE_TEST(effects, eq_magnitude_matches_the_cookbook) {
    d::ParametricEq eq;
    using E = d::ParametricEq;
    eq.set(E::kBandCount, 3);
    eq.set(E::param(0, E::kType), 0); eq.set(E::param(0, E::kHz), 1000); eq.set(E::param(0, E::kGainDb), 9); eq.set(E::param(0, E::kQ), 1.4f);
    eq.set(E::param(1, E::kType), 1); eq.set(E::param(1, E::kHz), 200); eq.set(E::param(1, E::kGainDb), -6); eq.set(E::param(1, E::kQ), 0.7071f);
    eq.set(E::param(2, E::kType), 4); eq.set(E::param(2, E::kHz), 60); eq.set(E::param(2, E::kGainDb), 0); eq.set(E::param(2, E::kQ), 0.7071f);
    for (double f : {100.0, 1000.0, 5000.0}) {
        eq.prepare(kRateF, 1, 512);
        std::vector<float> b = sine(48000, 1, 0, f, 0.25);
        run(eq, b, 1);
        const double measured = db(rms(b, 1, 0, 24000, 48000) / (0.25 / std::sqrt(2.0)));
        const double want = db(cookbook_magnitude(0, 1000, 9, 1.4, f) * cookbook_magnitude(1, 200, -6, 0.7071, f) * cookbook_magnitude(4, 60, 0, 0.7071, f));
        std::printf("    eq at %.0f Hz: %.3f dB, cookbook %.3f dB\n", f, measured, want);
        JAGE_CHECK(std::fabs(measured - want) < 0.05);
    }
}

// Acceptance: the compressor's static curve at five levels around and inside the knee.
JAGE_TEST(effects, compressor_static_curve) {
    using C = d::Compressor;
    for (double in_db : {-40.0, -22.0, -20.0, -18.0, -6.0}) {
        C c;
        c.set(C::kThresholdDb, -20); c.set(C::kRatio, 4); c.set(C::kKneeDb, 6); c.set(C::kAttackMs, 1); c.set(C::kReleaseMs, 50);
        c.prepare(kRateF, 1, 512);
        const float level = static_cast<float>(std::pow(10.0, in_db / 20));
        std::vector<float> b(24000, level);
        run(c, b, 1);
        const double out_db = db(static_cast<double>(b.back()));
        const double want = compressor_curve(in_db, -20, 4, 6);
        std::printf("    in %.1f dB: out %.3f dB, curve %.3f dB, reduction %.3f dB\n", in_db, out_db, want, static_cast<double>(c.gain_reduction_db()));
        JAGE_CHECK(std::fabs(out_db - want) < 0.05);
    }
}

// Acceptance: attack and release times, the time to 63 percent of the change in gain reduction.
JAGE_TEST(effects, compressor_attack_and_release) {
    using C = d::Compressor;
    C c;
    c.set(C::kThresholdDb, -30); c.set(C::kRatio, 100); c.set(C::kKneeDb, 0); c.set(C::kAttackMs, 10); c.set(C::kReleaseMs, 100);
    c.prepare(kRateF, 1, 512);
    std::vector<float> in(96000, 0.001f);
    for (std::uint32_t f = 24000; f < 72000; ++f) in[f] = 1.0f;
    std::vector<float> out = in;
    run(c, out, 1);
    auto reduction = [&](std::uint32_t f) { return db(static_cast<double>(in[f])) - db(static_cast<double>(out[f])); };
    const double full = reduction(71999);
    std::uint32_t up = 24000, down = 72000;
    while (up < 72000 && reduction(up) < 0.632 * full) ++up;
    while (down < 96000 && reduction(down) > 0.368 * full) ++down;
    const std::uint32_t attack_frames = up - 24000, release_frames = down - 72000;
    std::printf("    reduction %.2f dB, attack %.2f ms (set 10), release %.2f ms (set 100; the decoupled detector's two poles)\n", full,
                attack_frames / 48.0, release_frames / 48.0);
    JAGE_CHECK(attack_frames > 432 && attack_frames < 528);
    JAGE_CHECK(release_frames > 4320 && release_frames < 6240);
}

// Acceptance: the echo's taps at time_ms and twice time_ms; ping-pong crosses the pair.
JAGE_TEST(effects, echo_taps) {
    using E = d::Echo;
    E e;
    e.set(E::kTimeMs, 100); e.set(E::kFeedback, 0.5f); e.set(E::kDampingHz, 20000);
    e.prepare(kRateF, 1, 512);
    std::vector<float> b(12000, 0.0f);
    b[0] = 1;
    run(e, b, 1);
    const auto first = std::max_element(b.begin(), b.begin() + 7000, [](float x, float y) { return std::fabs(x) < std::fabs(y); }) - b.begin();
    const auto second = std::max_element(b.begin() + 7000, b.end(), [](float x, float y) { return std::fabs(x) < std::fabs(y); }) - b.begin();
    float before = 0;
    for (std::size_t f = 0; f + 1 < 4800; ++f) before = std::max(before, std::fabs(b[f]));
    std::printf("    taps at %td and %td frames (4800, 9600), %.3f and %.3f\n", first, second, static_cast<double>(b[static_cast<std::size_t>(first)]), static_cast<double>(b[static_cast<std::size_t>(second)]));
    JAGE_CHECK(first == 4800 && second >= 9600 && second <= 9601 && before == 0);
    JAGE_CHECK(b[static_cast<std::size_t>(second)] / b[static_cast<std::size_t>(first)] > 0.4f && b[static_cast<std::size_t>(second)] / b[static_cast<std::size_t>(first)] < 0.55f);
    E p;
    p.set(E::kTimeMs, 100); p.set(E::kFeedback, 0.5f); p.set(E::kDampingHz, 20000); p.set(E::kPingPong, 1);
    p.prepare(kRateF, 2, 512);
    std::vector<float> s(2 * 12000, 0.0f);
    s[0] = 1;
    run(p, s, 2);
    std::printf("    ping-pong: left %.3f at 4800, right %.3f at 9600, left %.3f at 9600\n", static_cast<double>(s[2 * 4800]), static_cast<double>(s[2 * 9600 + 1]), static_cast<double>(s[2 * 9600]));
    JAGE_CHECK(s[2 * 4800] > 0.9f && s[2 * 4800 + 1] == 0 && s[2 * 9600 + 1] > 0.3f && std::fabs(s[2 * 9600]) < 1e-6f);
}

// Acceptance: the chorus's delay stays within delay_ms plus or minus depth_ms and sweeps that range.
JAGE_TEST(effects, chorus_delay_range) {
    using C = d::Chorus;
    C c;
    c.set(C::kRateHz, 1); c.set(C::kDepthMs, 4); c.set(C::kDelayMs, 15); c.set(C::kFeedback, 0);
    c.prepare(kRateF, 1, 512);
    constexpr std::uint32_t kGap = 2400;
    std::vector<float> b(96000, 0.0f);
    for (std::uint32_t f = 0; f < b.size(); f += kGap) b[f] = 1;
    run(c, b, 1);
    std::uint32_t lo = 100000, hi = 0;
    for (std::uint32_t p = 0; p + kGap <= b.size(); p += kGap)
        for (std::uint32_t k = 0; k < kGap; ++k)
            if (std::fabs(b[p + k]) > 0.05f) {
                lo = std::min(lo, k);
                hi = std::max(hi, k);
            }
    std::printf("    delays seen %u to %u frames, allowed %u to %u\n", lo, hi, 528u, 912u);
    JAGE_CHECK(lo + 3 >= 528 && hi <= 912 + 3);
    JAGE_CHECK(lo <= 528 + 24 && hi + 24 >= 912);
}

// Acceptance: with the oscillator frozen the notches sit where the all-pass chain's phase is an odd multiple of pi.
JAGE_TEST(effects, phaser_notch_frequencies) {
    using P = d::Phaser;
    for (int stages : {4, 6}) {
        P p;
        p.set(P::kRateHz, 0); p.set(P::kFeedback, 0); p.set(P::kStages, static_cast<float>(stages)); p.set(P::kCentreHz, 1000);
        p.prepare(kRateF, 1, 512);
        std::vector<float> b(8192, 0.0f);
        b[0] = 1;
        run(p, b, 1);
        jage::audio::fft::Real t(8192);
        std::vector<float> re(4097), im(4097);
        t.forward(b.data(), re.data(), im.data());
        const double tn = std::tan(kPi * 1000 / kRate);
        for (int m = 0; 2 * m + 1 < stages; ++m) {
            const double want = kRate / kPi * std::atan(tn * std::tan((2 * m + 1) * kPi / (2 * stages)));
            const std::uint32_t from = static_cast<std::uint32_t>(want * 0.8 / (kRate / 8192)), to = static_cast<std::uint32_t>(want * 1.25 / (kRate / 8192));
            std::uint32_t best = from;
            double least = 1e30;
            for (std::uint32_t k = from; k <= to; ++k) {
                const double mag = std::sqrt(sq(re[k]) + sq(im[k]));
                if (mag < least) { least = mag; best = k; }
            }
            const double found = best * (kRate / 8192);
            std::printf("    %d stages: notch at %.1f Hz (%.1f dB), formula %.1f Hz\n", stages, found, db(least), want);
            JAGE_CHECK(std::fabs(found - want) <= 2 * kRate / 8192);
            JAGE_CHECK(least < 0.03);
        }
    }
}

// Acceptance: the distortion keeps a small sine's level at 0 dB drive, and its oversampling folds far less energy below the tone.
JAGE_TEST(effects, distortion_level_and_alias) {
    using D = d::Distortion;
    D small;
    small.set(D::kDriveDb, 0); small.set(D::kToneHz, 20000); small.set(D::kLevelDb, 0);
    small.prepare(kRateF, 1, 512);
    std::vector<float> b = sine(48000, 1, 0, 1000, 0.01);
    run(small, b, 1);
    const double level = db(rms(b, 1, 0, 24000, 48000) / (0.01 / std::sqrt(2.0)));
    std::printf("    small sine at 0 dB drive: %.3f dB\n", level);
    JAGE_CHECK(std::fabs(level) < 1);
    D hard;
    hard.set(D::kDriveDb, 24); hard.set(D::kToneHz, 20000); hard.set(D::kLevelDb, 0);
    hard.prepare(kRateF, 1, 512);
    std::vector<float> tone = sine(8192 * 3, 1, 0, 15000, 0.5);
    std::vector<float> naive(8192);
    const double drive = std::pow(10.0, 24.0 / 20);
    for (std::uint32_t f = 0; f < 8192; ++f) naive[f] = static_cast<float>(std::tanh(drive * static_cast<double>(tone[8192 * 2 + f])));
    run(hard, tone, 1);
    const std::vector<float> last(tone.begin() + 8192 * 2, tone.end());
    const double os = db(std::sqrt(alias_share(last))), plain = db(std::sqrt(alias_share(naive)));
    std::printf("    15 kHz at 24 dB drive: energy below the tone %.1f dB of all at twice the rate, %.1f dB without oversampling\n", os, plain);
    JAGE_CHECK(os < plain - 6);
    JAGE_CHECK(os < -12);
}

// Acceptance: each effect on a 7.1 bus touches the channels manual 30 names and no other.
JAGE_TEST(effects, surround_channels_follow_the_rules) {
    constexpr std::uint32_t kCh = 8, kFrames = 9600;
    {
        using E = d::ParametricEq;
        E eq;
        eq.set(E::kBandCount, 1); eq.set(E::param(0, E::kGainDb), 12); eq.set(E::param(0, E::kHz), 1000);
        eq.prepare(kRateF, kCh, 512);
        std::vector<float> b = sine(kFrames, kCh, 2, 1000, 0.1);
        run(eq, b, kCh);
        bool others = true;
        for (std::uint32_t f = 0; f < kFrames; ++f)
            for (std::uint32_t c = 0; c < kCh; ++c) others = others && (c == 2 || b[f * kCh + c] == 0);
        JAGE_CHECK(others && rms(b, kCh, 2, 4800, kFrames) > 0.2);
    }
    {
        using D = d::Distortion;
        D dist;
        dist.prepare(kRateF, kCh, 512);
        std::vector<float> b = sine(kFrames, kCh, 5, 440, 0.5);
        run(dist, b, kCh);
        bool others = true;
        for (std::uint32_t f = 0; f < kFrames; ++f)
            for (std::uint32_t c = 0; c < kCh; ++c) others = others && (c == 5 || b[f * kCh + c] == 0);
        JAGE_CHECK(others && rms(b, kCh, 5, 4800, kFrames) > 0.05);
    }
    {
        using C = d::Compressor;
        C comp;
        comp.prepare(kRateF, kCh, 512);
        std::vector<float> b(static_cast<std::size_t>(kFrames) * kCh, 0.0f);
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            b[f * kCh + 3] = 1.0f;
            b[f * kCh + 0] = 0.01f;
        }
        run(comp, b, kCh);
        std::printf("    compressor: a loud LFE alone reduces %.4f dB\n", static_cast<double>(comp.gain_reduction_db()));
        JAGE_CHECK(comp.gain_reduction_db() == 0 && b[(kFrames - 1) * kCh] == 0.01f);
        C loud;
        loud.prepare(kRateF, kCh, 512);
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            b[f * kCh + 0] = 1.0f;
            b[f * kCh + 3] = 0.1f;
        }
        run(loud, b, kCh);
        JAGE_CHECK(loud.gain_reduction_db() > 6 && b[(kFrames - 1) * kCh + 3] < 0.05f);
    }
    {
        using E = d::Echo;
        for (int ping = 0; ping < 2; ++ping)
            for (std::uint32_t src : {0u, 2u, 3u, 4u, 6u}) {
                E e;
                e.set(E::kTimeMs, 50); e.set(E::kFeedback, 0.5f); e.set(E::kPingPong, static_cast<float>(ping));
                e.prepare(kRateF, kCh, 512);
                std::vector<float> b(static_cast<std::size_t>(kFrames) * kCh, 0.0f);
                b[src] = 1;
                run(e, b, kCh);
                const std::uint32_t partner = ping == 0 || src == 2 || src == 3 ? src : (src % 2 == 0 ? src + 1 : src - 1);
                bool ok = true;
                for (std::uint32_t f = 0; f < kFrames; ++f)
                    for (std::uint32_t c = 0; c < kCh; ++c)
                        if (c != src && c != partner) ok = ok && b[f * kCh + c] == 0;
                ok = ok && std::fabs(b[2400 * kCh + src]) > 0.9f && std::fabs(b[4800 * kCh + partner]) > 0.1f;
                if (!ok) std::printf("    echo ping-pong %d from channel %u leaves its pair\n", ping, src);
                JAGE_CHECK(ok);
            }
    }
    std::vector<float> noise(static_cast<std::size_t>(kFrames) * kCh);
    std::uint32_t seed = 1;
    for (std::size_t i = 0; i < noise.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        noise[i] = static_cast<float>(seed >> 8) / 16777216.0f - 0.5f;
    }
    for (std::uint32_t f = 0; f < kFrames; ++f) noise[f * kCh + 1] = noise[f * kCh + 0];
    auto check_lfe = [&](auto& effect, const char* name) {
        effect.prepare(kRateF, kCh, 512);
        std::vector<float> b = noise;
        run(effect, b, kCh);
        bool lfe = true, moved = false, pair_differs = false;
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            lfe = lfe && b[f * kCh + 3] == noise[f * kCh + 3];
            moved = moved || b[f * kCh + 4] != noise[f * kCh + 4];
            pair_differs = pair_differs || b[f * kCh] != b[f * kCh + 1];
        }
        std::printf("    %s: LFE unchanged %d, surround processed %d, front pair a quarter turn apart %d\n", name, lfe, moved, pair_differs);
        JAGE_CHECK(lfe && moved && pair_differs);
    };
    d::Chorus chorus;
    check_lfe(chorus, "chorus");
    d::Phaser phaser;
    check_lfe(phaser, "phaser");
}

// Acceptance: a parameter ramp produces no step above the ramp's on a steady sine.
JAGE_TEST(effects, ramps_have_no_step) {
    constexpr double kHz = 100, kAmp = 0.05;
    auto largest_step = [&](auto& effect, std::uint32_t param, float from, float to, double top_gain) {
        effect.set(param, from);
        effect.prepare(kRateF, 1, 512);
        std::vector<float> b = sine(256 * 187, 1, 0, kHz, kAmp);
        float prev = 0, step = 0;
        for (std::uint32_t f = 0; f < 256 * 187; f += 256) {
            if (f == 256 * 40) effect.set(param, to);
            effect.process(b.data() + f, 256, 1);
            for (std::uint32_t i = f; i < f + 256; ++i) {
                if (i > 256 * 20) step = std::max(step, std::fabs(b[i] - prev));
                prev = b[i];
            }
        }
        const double bound = 1.1 * 2 * kAmp * top_gain * std::sin(kPi * kHz / kRate);
        return std::pair<double, double>(static_cast<double>(step), bound);
    };
    d::ParametricEq eq;
    eq.set(d::ParametricEq::kBandCount, 1);
    eq.set(d::ParametricEq::param(0, d::ParametricEq::kHz), 100);
    const auto [eq_step, eq_bound] = largest_step(eq, d::ParametricEq::param(0, d::ParametricEq::kGainDb), 0, 12, std::pow(10.0, 12.0 / 20));
    d::Compressor comp;
    const auto [c_step, c_bound] = largest_step(comp, d::Compressor::kMakeupDb, 0, 12, std::pow(10.0, 12.0 / 20));
    d::Distortion dist;
    dist.set(d::Distortion::kDriveDb, 0);
    dist.set(d::Distortion::kToneHz, 20000);
    const auto [d_step, d_bound] = largest_step(dist, d::Distortion::kLevelDb, -12, 6, std::pow(10.0, 6.0 / 20));
    std::printf("    largest step: eq %.5f (bound %.5f), compressor %.5f (%.5f), distortion %.5f (%.5f)\n", eq_step, eq_bound, c_step, c_bound, d_step, d_bound);
    JAGE_CHECK(eq_step < eq_bound && c_step < c_bound && d_step < d_bound);
}

// The sweeps while the oscillators run: the chorus against the tone at its two moving delays, the phaser against its stages with every
// frame's own coefficient.
JAGE_TEST(effects, a_running_chorus_and_phaser_follow_their_oscillators) {
    constexpr std::uint32_t kFrames = 256 * 188;
    const auto tone = [](double frame, std::uint32_t c) { return 0.25 * std::sin(2 * kPi * 310 * frame / kRate + 1.1 * c); };
    const auto played = [&](auto& effect) {
        std::vector<float> b(std::size_t{kFrames} * 2);
        for (std::uint32_t f = 0; f < kFrames; ++f)
            for (std::uint32_t c = 0; c < 2; ++c) b[std::size_t{f} * 2 + c] = static_cast<float>(tone(f, c));
        effect.prepare(kRateF, 2, 512);
        run(effect, b, 2);
        return b;
    };
    using C = d::Chorus;
    C chorus;
    chorus.set(C::kRateHz, 2); chorus.set(C::kDepthMs, 4); chorus.set(C::kDelayMs, 15); chorus.set(C::kFeedback, 0);
    const std::vector<float> doubled = played(chorus);
    double apart = 0;
    for (std::uint32_t f = 2000; f < kFrames; ++f)
        for (std::uint32_t c = 0; c < 2; ++c) {
            double want = 0;
            for (int k = 0; k < 2; ++k) want += 0.5 * tone(f - 0.001 * kRate * (15 + 4 * std::sin(2 * kPi * (2 * f / kRate + 0.25 * c + 0.5 * k))), c);
            apart = std::max(apart, std::fabs(static_cast<double>(doubled[std::size_t{f} * 2 + c]) - want));
        }
    using P = d::Phaser;
    P phaser;
    phaser.set(P::kRateHz, 2); phaser.set(P::kDepth, 1); phaser.set(P::kFeedback, 0.5f); phaser.set(P::kStages, 4); phaser.set(P::kCentreHz, 1000); phaser.set(P::kSpread, 4);
    const std::vector<float> swept = played(phaser);
    double off = 0;
    for (std::uint32_t c = 0; c < 2; ++c) {
        double s[4]{}, last = 0;
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            const double hz = 1000 * std::exp2(2 * std::sin(2 * kPi * (2 * (f + 1) / kRate + 0.25 * c))), tn = std::tan(kPi * hz / kRate), a = (tn - 1) / (tn + 1);
            double u = tone(f, c) + 0.5 * last;
            for (double& z : s) {
                const double y = a * u + z;
                z = u - a * y;
                u = y;
            }
            last = u;
            off = std::max(off, std::fabs(static_cast<double>(swept[std::size_t{f} * 2 + c]) - 0.5 * (tone(f, c) + u)));
        }
    }
    std::printf("    chorus %.6f, phaser %.6f from the reference at most\n", apart, off);
    JAGE_CHECK(apart < 2e-4 && off < 2e-4);
}

// Bugs: a switch (a band's type, the band count, ping-pong, the clip's mode, the stages) and a jump of a corner or a delay clicked.
JAGE_TEST(effects, a_switch_or_a_jump_makes_no_click) {
    constexpr std::uint32_t kBlock = 256, kChange = 40, kBlocks = 90;
    // the largest second difference of a 310 Hz pair around the change: a step shows whole in it, the tone itself with 0.0004
    const auto bend = [&](auto& effect, std::uint32_t param, float to) {
        effect.prepare(kRateF, 2, 512);
        std::vector<float> b(std::size_t{kBlock} * kBlocks * 2);
        for (std::size_t i = 0; i < b.size() / 2; ++i)
            for (std::size_t c = 0; c < 2; ++c) b[i * 2 + c] = static_cast<float>(0.25 * std::sin(2 * kPi * 310 * static_cast<double>(i) / kRate + 1.1 * static_cast<double>(c)));
        for (std::uint32_t k = 0; k < kBlocks; ++k) {
            if (k == kChange) effect.set(param, to);
            effect.process(b.data() + std::size_t{k} * kBlock * 2, kBlock, 2);
        }
        float most = 0;
        for (std::size_t i = (std::size_t{kChange} * kBlock - 2) * 2; i < std::size_t{kChange + 8} * kBlock * 2; ++i) most = std::max(most, std::fabs(b[i] - 2 * b[i - 2] + b[i - 4]));
        return most;
    };
    using Q = d::ParametricEq;
    const auto band = [](Q& q, float type, float hz, float gain, float width) {
        q.set(Q::kBandCount, 1);
        q.set(Q::param(0, Q::kType), type);
        q.set(Q::param(0, Q::kHz), hz);
        q.set(Q::param(0, Q::kGainDb), gain);
        q.set(Q::param(0, Q::kQ), width);
    };
    const auto check = [](const char* what, float most) {
        std::printf("    %s: %.5f\n", what, static_cast<double>(most));
        JAGE_CHECK(most < 0.006f);  // a click is 0.02 and more
    };
    Q type, bands, corner;
    band(type, 0, 1000, 12, 1);
    check("eq peak to low-pass", bend(type, Q::param(0, Q::kType), 3));
    band(bands, 0, 310, 12, 1);
    check("eq one band to none", bend(bands, Q::kBandCount, 0));
    band(corner, 3, 200, 0, 0.7f);
    check("eq corner 200 to 8000 Hz", bend(corner, Q::param(0, Q::kHz), 8000));
    d::Compressor detector;
    check("compressor peak to rms", bend(detector, d::Compressor::kRms, 1));
    d::Compressor fast;
    fast.set(d::Compressor::kThresholdDb, -24);
    fast.set(d::Compressor::kAttackMs, 0.1f);
    fast.set(d::Compressor::kRms, 1);
    const float stepped = bend(fast, d::Compressor::kRms, 0);
    check("compressor rms to peak, attack 0.1 ms", stepped);
    JAGE_CHECK(stepped < 0.001f);  // 0.004 when the detector changed at once
    d::Echo echo;
    echo.set(d::Echo::kTimeMs, 20);
    check("echo ping-pong on", bend(echo, d::Echo::kPingPong, 1));
    d::Distortion mode, tone;
    check("distortion soft to hard", bend(mode, d::Distortion::kMode, 1));
    tone.set(d::Distortion::kDriveDb, 0);
    tone.set(d::Distortion::kToneHz, 500);
    check("distortion tone 500 to 20000 Hz", bend(tone, d::Distortion::kToneHz, 20000));
    d::Chorus chorus;
    chorus.set(d::Chorus::kDelayMs, 5);
    check("chorus delay 5 to 40 ms", bend(chorus, d::Chorus::kDelayMs, 40));
    d::Phaser more, fewer, centre;
    check("phaser 4 to 12 stages", bend(more, d::Phaser::kStages, 12));
    fewer.set(d::Phaser::kStages, 12);
    check("phaser 12 to 2 stages", bend(fewer, d::Phaser::kStages, 2));
    centre.set(d::Phaser::kCentreHz, 100);
    check("phaser centre 100 to 8000 Hz", bend(centre, d::Phaser::kCentreHz, 8000));
}

// Acceptance: parameters by name, clamped, non-finite values ignored.
JAGE_TEST(effects, parameters_by_name) {
    for (int t = 0; t < 8; ++t) {
        const auto type = static_cast<d::EffectType>(t);
        d::EffectType back{};
        JAGE_CHECK(d::effect_type_from_name(d::effect_type_name(type), back) && back == type);
        const auto params = d::effect_params(type);
        JAGE_CHECK(!params.empty());
        for (std::size_t i = 0; i < params.size(); ++i) JAGE_CHECK(d::effect_param_index(type, params[i].name) == static_cast<int>(i));
    }
    JAGE_CHECK(d::effect_param_index(d::EffectType::Compressor, "nothing") == -1);
    JAGE_CHECK(d::effect_param_index(d::EffectType::Eq, "b7_q") == 31 && d::effect_param_index(d::EffectType::Eq, "bands") == 32);
    d::EffectType none{};
    JAGE_CHECK(!d::effect_type_from_name("flanger", none));
    d::ParamRamp r;
    r.init(d::EffectType::Echo);
    r.set(d::Echo::kTimeMs, 5000);
    JAGE_CHECK(r.target[d::Echo::kTimeMs] == 2000);
    r.set(d::Echo::kTimeMs, std::nanf(""));
    r.set(d::Echo::kFeedback, INFINITY);
    JAGE_CHECK(r.target[d::Echo::kTimeMs] == 2000 && r.target[d::Echo::kFeedback] == 0.4f);
}

// Acceptance: a steady process allocates nothing; the time per second of stereo audio is printed.
JAGE_TEST(effects, steady_process_allocates_nothing) {
    constexpr std::uint32_t kBlock = 512, kBlocks = 94;
    std::vector<float> b = sine(kBlock, 2, 0, 440, 0.3);
    auto measure = [&](auto& effect, const char* name) {
        effect.prepare(kRateF, 2, kBlock);
        effect.process(b.data(), kBlock, 2);
        jage::test_alloc::start();
        const auto t0 = std::chrono::steady_clock::now();
        for (std::uint32_t i = 0; i < kBlocks; ++i) effect.process(b.data(), kBlock, 2);
        const auto t1 = std::chrono::steady_clock::now();
        const std::uint64_t allocations = jage::test_alloc::stop().thread_count;
        const double us = std::chrono::duration<double, std::micro>(t1 - t0).count() * kRate / (kBlock * kBlocks);
        std::printf("    %s: %.1f microseconds per second of stereo audio, %llu allocations\n", name, us, static_cast<unsigned long long>(allocations));
        if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
    };
    d::ParametricEq eq;
    eq.set(d::ParametricEq::kBandCount, 8);
    for (std::uint32_t band = 0; band < 8; ++band) eq.set(d::ParametricEq::param(band, d::ParametricEq::kGainDb), 3);
    measure(eq, "eq, 8 bands");
    d::Compressor comp;
    measure(comp, "compressor");
    d::Echo echo;
    measure(echo, "echo");
    d::Distortion dist;
    measure(dist, "distortion");
    d::Chorus chorus;
    measure(chorus, "chorus");
    d::Phaser phaser;
    measure(phaser, "phaser");
    if (!jage::test_alloc::counts()) std::printf("    allocations not counted: %s\n", jage::test_alloc::not_counted());
}
