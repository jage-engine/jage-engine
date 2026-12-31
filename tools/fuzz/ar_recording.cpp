// JAGE's AR recording "JAGEAR", versions 1 and 2: decode_recording on any bytes returns the recording or the reason, a decoded recording
// encodes back to its bytes, and the inspection's motion bands and clock offset take whatever it accepts.
#include <algorithm>
#include <string>

#include "fuzz.hpp"
#include "jage/ar/inspect.hpp"
#include "jage/ar/recording.hpp"

namespace {

namespace ar = jage::ar;

int run(std::span<const std::uint8_t> input) {
    ar::Recording r;
    std::string error;
    if (ar::decode_recording(input, r, error) != ar::Status::Ok) return 0;
    const std::vector<std::uint8_t> again = ar::encode_recording(r);
    if (!std::equal(again.begin(), again.end(), input.begin(), input.end())) return 1;
    std::vector<ar::PoseSample> poses;
    std::vector<ar::ImuSample> imu;
    for (const ar::RecordedFrame& f : r.frames) {
        poses.push_back({f.frame.timestamp_ns, f.frame.sensor.physical.rotation, f.frame.tracking == ar::TrackingState::Tracking});
        imu.insert(imu.end(), f.imu.begin(), f.imu.end());
    }
    (void)ar::imu_track(imu, ar::ImuKind::Gyroscope, ar::kImuBandEdges);
    (void)ar::imu_track(imu, ar::ImuKind::Accelerometer, ar::kImuBandEdges);
    (void)ar::imu_time_offset(poses, imu, 20);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    ar::SynthesisOptions small;
    small.frames = 3;
    small.image_width = 4;
    small.image_height = 3;
    small.imu_hz = 60;
    ar::SynthesisOptions first = small;
    first.version = 1;
    // a negative zero in the physical pose of a frame without the pose's flag, and motion samples with a gap of 1000 s
    ar::Recording zero = ar::synthesize_recording(small);
    ar::CameraSensor& sensor = zero.frames[1].frame.sensor;
    sensor.present = static_cast<std::uint8_t>(sensor.present & ~ar::kSensorPose);
    sensor.physical = {};
    sensor.physical.rotation.x = -0.0f;
    ar::Recording gap = ar::synthesize_recording(small);
    std::vector<ar::ImuSample>& last = gap.frames.back().imu;
    last.clear();
    for (const std::int64_t t : {std::int64_t{1}, std::int64_t{2}, std::int64_t{3}, std::int64_t{1000000000000}}) last.push_back({ar::ImuKind::Gyroscope, t, {0, 0, 1}});
    for (ar::RecordedFrame& f : gap.frames)
        if (&f != &gap.frames.back()) f.imu.clear();
    return {ar::encode_recording(ar::synthesize_recording(first)), ar::encode_recording(ar::synthesize_recording(small)), ar::encode_recording(zero),
            ar::encode_recording(gap)};
}

}  // namespace

JAGE_FUZZ_HARNESS(ar_recording, run, seeds);
