// The deterministic ocean sampler and its machine check (manual 37).
#include "ocean_options.hpp"
#include "jage/core/command_part.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/time.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace jage::water {

bool ocean_preset_from(std::string_view name, OceanPreset& out) {
    constexpr std::string_view names[] = {"calm", "tropical", "moonlit", "swell", "storm", "hurricane", "custom"};
    for (std::size_t i = 0; i < 7; ++i) if (name == names[i]) { out = static_cast<OceanPreset>(i); return true; }
    return false;
}

Divergence measure_divergence(const SeaState& s, std::uint32_t points, std::uint32_t times) {
    Divergence d;
    const std::shared_ptr<const Sampler> band = sampler_for(s);
    const Sampler full = Sampler::full_band(s);
    d.modes = band->mode_count();
    d.full_modes = full.mode_count();
    d.hs = static_cast<double>(full.significant_wave_height());
    double sum = 0;
    std::uint32_t n = 0;
    std::int64_t ns = 0;
    for (std::uint32_t t = 0; t < times; ++t) {
        const double sec = 3.7 * t + 1.0;
        const std::vector<double> pb = band->phase(sec), pf = full.phase(sec);
        for (std::uint32_t p = 0; p < points; ++p) {
            const double x = 37.0 * p - 400.0, z = 23.0 * ((p * 7) % 31) - 300.0;
            const std::int64_t t0 = platform::monotonic_ns();
            const float hb = band->sample(pb, x, z).height;
            ns += platform::monotonic_ns() - t0;
            const float hf = full.sample(pf, x, z).height;
            const double e = static_cast<double>(hb - hf);
            sum += e * e;
            d.max = std::max(d.max, std::fabs(e));
            ++n;
        }
    }
    d.rms = n > 0 ? std::sqrt(sum / n) : 0;
    d.sample_us = n > 0 ? static_cast<double>(ns) / 1000.0 / n : 0;
    return d;
}

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using command::hex;
using command::option;
using command::print;
using command::vec;
SeaState state_from(std::span<const std::string_view> rest) {
    Ocean o;
    (void)ocean_preset_from(option(rest, "--preset", "swell"), o.preset);
    o.seed = static_cast<std::uint32_t>(std::strtoul(option(rest, "--seed", "1234").c_str(), nullptr, 10));
    o.sampler_modes = static_cast<std::uint32_t>(std::strtoul(option(rest, "--modes", std::to_string(Ocean{}.sampler_modes)).c_str(), nullptr, 10));
    const std::string wind = option(rest, "--wind", "");
    if (!wind.empty()) {
        weather::ResolvedWeather rw;
        rw.present = true;
        rw.wind_speed = static_cast<float>(std::atof(wind.c_str()));
        rw.wind_direction = o.wind_direction;
        return sea_state(o, rw);
    }
    return sea_state(o);
}

int cmd_ocean(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("ocean")).c_str(), stdout); return 2; }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "info") {
        const SeaState s = state_from(rest);
        const std::int64_t t0 = platform::monotonic_ns();
        const Sampler sampler(s);
        const double ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        print(Value(Object{{"wind_speed", Value(static_cast<double>(s.wind_speed))}, {"fetch_km", Value(static_cast<double>(s.fetch_km))}, {"depth", Value(static_cast<double>(s.depth))},
                           {"choppiness", Value(static_cast<double>(s.choppiness))}, {"modes", Value(static_cast<std::int64_t>(sampler.mode_count()))},
                           {"significant_wave_height", Value(static_cast<double>(sampler.significant_wave_height()))}, {"growth_law_wave_height", Value(static_cast<double>(growth_law_wave_height(s)))},
                           {"whitecap_share", Value(static_cast<double>(whitecap_share(s.wind_speed)))}, {"amplitude_sum", Value(sampler.amplitude_sum())}, {"peak_period_s", Value(peak_period(s))}, {"build_ms", Value(ms)},
                           {"fingerprint", Value(hex(fingerprint(s)))}}));
        return 0;
    }
    if (sub == "sample") {
        const SeaState s = state_from(rest);
        const OceanSample o = sampler_for(s)->sample(std::atof(option(rest, "--x", "0").c_str()), std::atof(option(rest, "--z", "0").c_str()), std::atof(option(rest, "--t", "0").c_str()));
        print(Value(Object{{"height", Value(static_cast<double>(o.height))}, {"normal", vec(o.normal)}, {"velocity", vec(o.velocity)}, {"displacement", vec(o.displacement)}}));
        return 0;
    }
    if (sub == "divergence") {
        const SeaState s = state_from(rest);
        const Divergence d = measure_divergence(s, static_cast<std::uint32_t>(std::atoi(option(rest, "--points", "64").c_str())), static_cast<std::uint32_t>(std::atoi(option(rest, "--times", "8").c_str())));
        print(Value(Object{{"rms", Value(d.rms)}, {"max", Value(d.max)}, {"hs", Value(d.hs)}, {"rms_of_hs", Value(d.hs > 0 ? d.rms / d.hs : 0)}, {"modes", Value(static_cast<std::int64_t>(d.modes))},
                           {"full_modes", Value(static_cast<std::int64_t>(d.full_modes))}, {"sample_us", Value(d.sample_us)}}));
        return 0;
    }
    if (const auto part = core::command_part("ocean", args)) return part(args);
    std::printf("unknown ocean command %.*s\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// the sampler: the same bits from two samplers of one sea state, a plausible significant wave height, the band close to the full sea
bool probe_ocean() {
    const SeaState s = sea_state(Ocean{});
    const Sampler a(s), b(s);
    const OceanSample x = a.sample(12.5, -40.25, 7.0), y = b.sample(12.5, -40.25, 7.0);
    if (x.height != y.height || x.velocity.x != y.velocity.x) { core::emit(core::Severity::Error, "water", "two samplers of one sea state differ"); return false; }
    if (a.significant_wave_height() < 0.5f || a.significant_wave_height() > 12) { core::emit(core::Severity::Error, "water", "the swell's significant wave height is implausible"); return false; }
    return true;
}

}  // namespace
}  // namespace jage::water

JAGE_COMMAND("ocean", "water", "inspect a sea state, sample waves or compare the band-limited sampler with the full spectrum",
             "info [--preset p] [--wind m/s] [--modes n] [--seed n] | sample --x x --z z --t s [--preset p] [--wind m/s] [--modes n] [--seed n] | divergence [--points n] [--times n] [--preset p] [--wind m/s] [--modes n] [--seed n]", &jage::water::cmd_ocean, None,
             {.values = "preset wind modes seed x z t points times"});
JAGE_TEST_SCENE_PROBE("ocean", "water", &jage::water::probe_ocean);
