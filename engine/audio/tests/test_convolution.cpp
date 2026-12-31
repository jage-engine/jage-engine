// Convolution reverb (manual 30, "Convolution"): the real transform, the partitioned convolver against direct convolution, latency, allocations.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include "jage/audio/convolution.hpp"
#include "jage/audio/fft.hpp"
#include "jage/core/rng.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace d = jage::audio::dsp;
namespace fft = jage::audio::fft;

namespace {
constexpr double kPi = 3.14159265358979323846;

std::vector<float> noise(std::size_t n, std::uint64_t index, float amp = 1) {
    jage::core::Rng r = jage::core::Rng::stream(7, "test.convolution", 0, index);
    std::vector<float> v(n);
    for (float& x : v) x = static_cast<float>(r.uniform(-1.0, 1.0)) * amp;
    return v;
}

// A decaying noise response, interleaved, `lead` frames of silence first.
std::vector<float> response(std::uint32_t frames, std::uint32_t channels, std::uint32_t lead, double seconds) {
    std::vector<float> v = noise(static_cast<std::size_t>(frames) * channels, 100 + channels);
    for (std::uint32_t f = 0; f < frames; ++f)
        for (std::uint32_t c = 0; c < channels; ++c)
            v[static_cast<std::size_t>(f) * channels + c] = f < lead ? 0.0f : v[static_cast<std::size_t>(f) * channels + c] * static_cast<float>(std::exp(-6.9 * (f - lead) / (seconds * 48000)));
    return v;
}

// Runs a convolver over interleaved stereo input in callbacks of `block` frames.
std::vector<float> convolve(d::Convolver& c, const std::vector<float>& in, std::uint32_t block) {
    std::vector<float> out(in.size());
    const std::uint32_t frames = static_cast<std::uint32_t>(in.size() / 2);
    for (std::uint32_t f = 0; f < frames; f += block) {
        const std::uint32_t n = std::min(block, frames - f);
        c.process(in.data() + 2 * static_cast<std::size_t>(f), out.data() + 2 * static_cast<std::size_t>(f), n);
    }
    return out;
}
}  // namespace

// Acceptance: the real transform round-trips and matches a naive DFT at both sizes.
JAGE_TEST(convolution, fft_round_trip_and_naive_dft) {
    for (std::uint32_t n : {512u, 8192u}) {
        fft::Real t(n);
        const std::vector<float> x = noise(n, n);
        std::vector<float> re(n / 2 + 1), im(n / 2 + 1), back(n);
        t.forward(x.data(), re.data(), im.data());
        t.inverse(re.data(), im.data(), back.data());
        double worst_dft = 0, largest = 0, worst_back = 0;
        for (std::uint32_t k = 0; k <= n / 2; ++k) {
            double sr = 0, si = 0;
            for (std::uint32_t i = 0; i < n; ++i) {
                const double a = -2 * kPi * static_cast<double>((static_cast<std::uint64_t>(k) * i) % n) / n;
                sr += static_cast<double>(x[i]) * std::cos(a);
                si += static_cast<double>(x[i]) * std::sin(a);
            }
            worst_dft = std::max({worst_dft, std::fabs(sr - static_cast<double>(re[k])), std::fabs(si - static_cast<double>(im[k]))});
            largest = std::max(largest, std::sqrt(sr * sr + si * si));
        }
        for (std::uint32_t i = 0; i < n; ++i) worst_back = std::max(worst_back, static_cast<double>(std::fabs(back[i] - x[i])));
        std::printf("    %u points: largest error against the DFT %.2e of a largest bin %.1f, round trip %.2e\n", n, worst_dft, largest, worst_back);
        JAGE_CHECK(worst_dft < 1e-4 * largest);
        JAGE_CHECK(worst_back < 1e-5);
    }
}

// Acceptance: the output equals the direct convolution of a noise burst with a 1 s response at four callback lengths, 1, 2 and 4 channels.
JAGE_TEST(convolution, matches_direct_convolution) {
    constexpr std::uint32_t kIr = 48000, kBurst = 2400, kFrames = 52000;
    std::vector<float> in(2 * static_cast<std::size_t>(kFrames), 0.0f);
    const std::vector<float> burst = noise(2 * static_cast<std::size_t>(kBurst), 1, 0.5f);
    std::copy(burst.begin(), burst.end(), in.begin());
    for (std::uint32_t channels : {1u, 2u, 4u}) {
        const std::vector<float> ir = response(kIr, channels, 0, 0.5);
        std::vector<double> want(2 * static_cast<std::size_t>(kFrames), 0.0);
        for (std::uint32_t o = 0; o < 2; ++o)
            for (std::uint32_t c = 0; c < 2; ++c) {
                int h = -1;
                double scale = 1;
                if (channels == 1) { h = 0; scale = 0.5; }
                else if (channels == 2) h = c == o ? static_cast<int>(o) : -1;
                else h = static_cast<int>(2 * c + o);
                if (h < 0) continue;
                for (std::uint32_t i = 0; i < kBurst; ++i) {
                    const double x = static_cast<double>(in[2 * static_cast<std::size_t>(i) + c]) * scale;
                    for (std::uint32_t k = 0; k < kIr && i + k + 256 < kFrames; ++k)
                        want[2 * static_cast<std::size_t>(i + k + 256) + o] += x * static_cast<double>(ir[static_cast<std::size_t>(k) * channels + static_cast<std::uint32_t>(h)]);
                }
            }
        const auto spectra = d::make_ir_spectra(ir.data(), kIr, channels, 0, 48000);
        JAGE_CHECK(spectra != nullptr);
        for (std::uint32_t block : {64u, 256u, 441u, 512u}) {
            d::Convolver conv;
            conv.prepare(48000, 512);
            conv.set(spectra);
            const std::vector<float> out = convolve(conv, in, block);
            double err = 0, ref = 0;
            for (std::size_t i = 0; i < out.size(); ++i) {
                const double e = static_cast<double>(out[i]) - want[i];
                err += e * e;
                ref += want[i] * want[i];
            }
            const double rel = std::sqrt(err / ref);
            std::printf("    %u channels, callbacks of %u frames: relative RMS error %.2e (latency %u)\n", channels, block, rel, conv.latency_frames());
            JAGE_CHECK(rel < 1e-4);
        }
    }
}

// Acceptance: the wet signal arrives latency_frames() after the response says, for a lead of 0 and of 300 frames.
JAGE_TEST(convolution, latency_is_the_reported_one) {
    for (std::uint32_t lead : {0u, 300u}) {
        std::vector<float> ir = response(24000, 2, lead + 1, 0.2);
        for (float& v : ir) v *= 0.01f;
        ir[2 * static_cast<std::size_t>(lead)] = 1;
        ir[2 * static_cast<std::size_t>(lead) + 1] = 1;
        d::Convolver conv;
        conv.prepare(48000, 512);
        conv.set(d::make_ir_spectra(ir.data(), 24000, 2, lead, 48000));
        std::vector<float> in(2 * 30000, 0.0f);
        in[2 * 1000] = 1;
        in[2 * 1000 + 1] = 1;
        const std::vector<float> out = convolve(conv, in, 441);
        std::size_t peak = 0;
        for (std::size_t f = 0; f < 30000; ++f)
            if (std::fabs(out[2 * f]) > std::fabs(out[2 * peak])) peak = f;
        std::printf("    lead %u: peak %zu frames after the dry impulse, lead + latency %u\n", lead, peak - 1000, lead + conv.latency_frames());
        JAGE_CHECK(peak - 1000 == lead + conv.latency_frames());
        JAGE_CHECK(conv.latency_frames() == (lead >= 256 ? 0u : 256u - lead));
    }
}

// Acceptance: a steady process allocates nothing; head block times, the tail schedule and the callbacks' cost are printed.
JAGE_TEST(convolution, steady_process_allocates_nothing) {
    constexpr std::uint32_t kIr = 144000;
    const std::vector<float> ir = response(kIr, 2, 0, 1.5);
    const auto spectra = d::make_ir_spectra(ir.data(), kIr, 2, 0, 48000);
    d::Convolver conv;
    conv.prepare(48000, 512);
    conv.set(spectra);
    const std::vector<float> in = noise(2 * 512, 3, 0.3f);
    std::vector<float> out(2 * 512);
    for (int i = 0; i < 400; ++i) conv.process(in.data(), out.data(), 512);
    conv.clear_times();
    jage::test_alloc::start();
    for (int i = 0; i < 400; ++i) conv.process(in.data(), out.data(), 512);
    const std::uint64_t allocations = jage::test_alloc::stop().thread_count;
    const d::ConvolverTimes& t = conv.times();
    const double mean = static_cast<double>(t.total_ns) / static_cast<double>(t.blocks) / 1000;
    std::printf("    3 s stereo: %u head and %u tail partitions, spectra %.2f MB, instance %.2f MB, %llu allocations\n", spectra->head_partitions,
                spectra->tail_partitions, static_cast<double>(spectra->bytes()) / 1e6, static_cast<double>(conv.bytes()) / 1e6, static_cast<unsigned long long>(allocations));
    std::printf("    head block mean %.2f us, slowest %.2f us (%.2f x the mean), tail steps %u per 16 blocks, at most %u in one block\n", mean,
                static_cast<double>(t.slowest_ns) / 1000, static_cast<double>(t.slowest_ns) / 1000 / mean, conv.tail_units(), t.most_tail_units);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
    JAGE_CHECK(t.most_tail_units <= conv.tail_units() / 16 + 1);
    for (std::uint32_t block : {64u, 128u, 256u, 512u}) {
        conv.reset();
        double slowest = 0, total = 0;
        const std::uint32_t calls = 48000 * 4 / block;
        for (std::uint32_t i = 0; i < calls; ++i) {
            const auto a = std::chrono::steady_clock::now();
            conv.process(in.data(), out.data(), block);
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - a).count();
            slowest = std::max(slowest, us);
            total += us;
        }
        std::printf("    callbacks of %u frames: mean %.2f us, slowest %.2f us\n", block, total / calls, slowest);
    }
}
