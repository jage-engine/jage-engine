#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"

// Auto exposure's metering and adaptation (manual 15, "Auto exposure"): what exposure.slang's histogram holds and how the CPU reads it.
namespace jage::renderer {

inline constexpr std::uint32_t kExposureBins = 64;
inline constexpr double kExposureHistogramMinEv = -10;  // the first bin's lower edge in EV100; a bin is half a stop
inline constexpr double kExposureBinsPerEv = 2;

// The histogram as the GPU wrote it: weights in sixteenths of a pixel, sums of the in-bin position in 256ths times the weight.
struct ExposureHistogram {
    std::array<std::uint32_t, kExposureBins> weight{}, position{};
};

struct ExposureMetering {
    bool valid = false;   // the window held weight
    double mean_ev100 = 0;  // the weighted mean EV100 of the pixels between the low and high percentiles
    double weight = 0;      // pixels in the histogram (sky pixels at their weight)
};

// The mean EV100 between `low_percent` and `high_percent` of the histogram's weight, boundary bins taken in part.
[[nodiscard]] ExposureMetering meter_exposure(const ExposureHistogram& histogram, double low_percent, double high_percent) noexcept;
// Where Auto adapts to: the metered mean within the limits, less the compensation.
[[nodiscard]] double exposure_target(double metered_ev100, const Exposure& settings) noexcept;
// The settings inside the ranges metering works in (manual 15, "Exposure volumes"); a value that is not finite takes its default.
[[nodiscard]] Exposure exposure_in_range(const Exposure& settings) noexcept;
// One step of adaptation over `seconds`: exponential towards the target with the time constant of its direction (0 or less: at once).
[[nodiscard]] double adapt_exposure(double current_ev100, double target_ev100, double seconds, double tau_brighter, double tau_darker) noexcept;
// The passes the mean form records for a frame rendered at this size (after render_scale): the log-luminance pass, one a 4 x 4 reduction down to one texel, the readback.
[[nodiscard]] std::uint32_t exposure_mean_passes(std::uint32_t width, std::uint32_t height, std::uint32_t stride) noexcept;

}  // namespace jage::renderer
