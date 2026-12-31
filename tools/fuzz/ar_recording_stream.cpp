// The record reader of JAGE's AR recording on any bytes: it ends or names a reason, never reads past a record, and agrees with decode_recording.
#include <string>

#include "fuzz.hpp"
#include "jage/ar/recording.hpp"

namespace {

namespace ar = jage::ar;

int run(std::span<const std::uint8_t> input) {
    ar::RecordingReader reader;
    std::string error;
    bool whole = reader.open(input, error) == ar::Status::Ok;
    std::size_t frames = 0, offset = reader.offset();
    while (whole) {
        ar::RecordKind kind = ar::RecordKind::End;
        if (reader.next(kind, error) != ar::Status::Ok) { whole = false; break; }
        if (reader.offset() < offset || reader.offset() > input.size()) return 1;
        offset = reader.offset();
        if (kind == ar::RecordKind::End) break;
        if (kind == ar::RecordKind::Frame) ++frames;
    }
    ar::Recording r;
    const bool decoded = ar::decode_recording(input, r, error) == ar::Status::Ok;
    if (decoded != whole) return 1;
    return decoded && r.frames.size() != frames ? 1 : 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    ar::SynthesisOptions o;
    o.frames = 4;
    o.image_width = 4;
    o.image_height = 2;
    o.imu_hz = 90;
    ar::Recording r = ar::synthesize_recording(o);
    r.frames[1].anchors.push_back({7, {{0.1f, 0, -1}, {0, 0, 0, 1}}, ar::TrackingState::Tracking, 1});
    ar::Detection d;
    d.frame_timestamp_ns = r.frames[1].frame.timestamp_ns;
    d.id = 3;
    d.hamming = 1;
    d.margin = 42.5f;
    d.corners[0] = {1, 1};
    d.corners[1] = {3, 1};
    d.corners[2] = {3, 2};
    d.corners[3] = {1, 2};
    r.frames[2].detections.push_back(d);
    r.footer.frames_dropped = 2;
    r.footer.imu_dropped = 5;
    std::vector<std::uint8_t> full = ar::encode_recording(r);
    std::vector<std::uint8_t> cut(full.begin(), full.end() - 56 - 8);
    return {full, cut};
}

}  // namespace

JAGE_FUZZ_HARNESS(ar_recording_stream, run, seeds);
