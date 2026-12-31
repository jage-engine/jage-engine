#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// What `jage ar inspect` computes from a ride recording (manual 40, "Ride recordings"): the vibration in bands and the motion clock's offset.
namespace jage::ar {

// The bands of the report, Hz: 0 to 2, 2 to 5, 5 to 10, 10 to 25, 25 to 100.
inline constexpr double kImuBandEdges[6] = {0, 2, 5, 10, 25, 100};

struct ImuBand {
    double low_hz = 0, high_hz = 0;
    double rms = 0;        // of the vector over its three axes: rad/s for the gyroscope, m/s^2 for the accelerometer
    bool covered = false;  // false when the band lies above half the sampling rate
};
struct ImuTrack {
    std::uint64_t samples = 0;
    double hz = 0;         // samples per second over the track
    std::vector<ImuBand> bands;
};
// Welch's estimate over 512-sample Hann segments of the track resampled at its median interval, each segment's mean removed;
// segments across a gap of more than four intervals are left out.
[[nodiscard]] ImuTrack imu_track(std::span<const ImuSample> samples, ImuKind kind, std::span<const double> edges);

struct PoseSample {
    std::int64_t timestamp_ns = 0;
    Quat rotation{};
    bool tracking = false;
};
struct TimeOffset {
    bool found = false;
    double offset_ms = 0;     // the motion samples' clock minus the frames' clock
    double correlation = 0;   // at the offset, of the frames' rotation rate with the gyroscope's over the same intervals
    std::uint32_t intervals = 0;
    double pose_rate_rms = 0; // rad/s
    std::string reason;       // why none was found
};
// Cross-correlates the rotation rate between consecutive tracked frames with the gyroscope integrated over the same intervals shifted
// by a lag, over +-search_ms in 1 ms steps (also around the first sample's time against the first frame's), then 0.02 ms steps around the best.
[[nodiscard]] TimeOffset imu_time_offset(std::span<const PoseSample> poses, std::span<const ImuSample> imu, double search_ms = 500);

}  // namespace jage::ar

JAGE_FP_STRICT_END
