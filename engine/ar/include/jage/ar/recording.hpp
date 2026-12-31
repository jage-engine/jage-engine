#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"

// JAGE's AR recording (manual 40, "Recording format"): little-endian, every count bounded on read; version 2 is a stream of records.
namespace jage::ar {

constexpr std::uint32_t kRecordingVersion = 2;
constexpr std::uint32_t kMaxFrames = 1u << 20;
constexpr std::uint32_t kMaxImageSide = 8192;
constexpr std::uint32_t kMaxPlanes = 1024;
constexpr std::uint32_t kMaxPolygon = 4096;
constexpr std::uint32_t kMaxPoints = 65536;
constexpr std::uint32_t kMaxTaps = 64;
constexpr std::uint32_t kMaxHits = 64;
constexpr std::uint32_t kMaxRecordedAnchors = 4096;
constexpr std::uint32_t kMaxImuPerRecord = 65536;
constexpr std::uint32_t kMaxDetectionsPerRecord = 4096;
constexpr std::int64_t kMaxTimestampNs = std::int64_t{1} << 60;  // timestamps, exposure and skew lie in 0 to this (36 years)

struct Tap {
    Vec2 screen{};
    std::vector<Hit> hits;  // the backend's answer at the time of the recording
};

struct RecordedFrame {
    Frame frame;  // new_image is not stored; index from version 2 on (the session's count, so a gap is a dropped frame)
    std::uint32_t image_width = 0, image_height = 0;
    std::vector<std::uint8_t> luminance;
    std::vector<Plane> planes;
    std::vector<FeaturePoint> points;
    std::vector<AnchorInfo> anchors;      // version 2: the session's anchors as of this frame
    // what came after this frame and before the next, in this order in the file
    std::vector<Tap> taps;
    std::vector<Detection> detections;    // version 2
    std::vector<ImuSample> imu;           // version 2
};

// The writer's counts at the end of a version 2 file; what did not fit the queue is counted here, never left out silently.
struct RecordingFooter {
    std::uint64_t frames = 0, frames_dropped = 0, imu = 0, imu_dropped = 0, detections = 0, detections_dropped = 0, taps_dropped = 0;
};

struct RecordingHeader {
    std::uint32_t version = kRecordingVersion;
    CameraConfig camera{};
    std::uint32_t view_width = 0, view_height = 0, display_rotation = 0;
    CaptureImages images = CaptureImages::Full;  // version 2
    std::uint32_t every = 1;                     // version 2
    std::uint32_t frames = 0;                    // version 1 only: the count in its header
};

struct Recording {
    std::uint32_t version = kRecordingVersion;
    CameraConfig camera{};
    std::uint32_t view_width = 0, view_height = 0, display_rotation = 0;
    CaptureImages images = CaptureImages::Full;
    std::uint32_t every = 1;
    RecordingFooter footer{};  // the dropped counts; the encoder writes the other counts from the frames
    std::vector<RecordedFrame> frames;
};

// Version 1 encodes what version 1 holds and leaves the version 2 fields out.
[[nodiscard]] std::vector<std::uint8_t> encode_recording(const Recording& r);
// Corrupt with the reason in error on any malformed or out-of-bounds input.
Status decode_recording(std::span<const std::uint8_t> bytes, Recording& out, std::string& error);
Status read_recording(std::string_view path, Recording& out, std::string& error);
Status write_recording(std::string_view path, const Recording& r);

enum class RecordKind : std::uint8_t { End = 0, Frame = 1, Taps = 2, Detections = 3, Imu = 4, Footer = 5 };

// Reads a recording one record at a time from a mapped file or bytes, so a long ride never sits decoded in memory; versions 1 and 2.
class RecordingReader {
public:
    Status open(std::string_view path, std::string& error);
    Status open(std::span<const std::uint8_t> bytes, std::string& error);  // the bytes outlive the reader
    [[nodiscard]] const RecordingHeader& header() const noexcept JAGE_LIFETIMEBOUND { return header_; }
    // The next record; End after the footer (version 2) or the last frame (version 1). A version 1 frame's taps follow it as a Taps record.
    Status next(RecordKind& kind, std::string& error);
    [[nodiscard]] const RecordedFrame& frame() const noexcept JAGE_LIFETIMEBOUND { return frame_; }  // taps, detections and imu empty
    [[nodiscard]] std::span<const Tap> taps() const noexcept JAGE_LIFETIMEBOUND { return taps_; }
    [[nodiscard]] std::span<const Detection> detections() const noexcept JAGE_LIFETIMEBOUND { return detections_; }
    [[nodiscard]] std::span<const ImuSample> imu() const noexcept JAGE_LIFETIMEBOUND { return imu_; }
    [[nodiscard]] const RecordingFooter& footer() const noexcept JAGE_LIFETIMEBOUND { return footer_; }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept JAGE_LIFETIMEBOUND { return bytes_; }
    [[nodiscard]] std::size_t offset() const noexcept { return at_; }

private:
    Status start(std::string& error);
    Status fail(std::string& error, std::string why);
    platform::MappedFile map_;
    std::span<const std::uint8_t> bytes_;
    std::size_t at_ = 0;
    RecordingHeader header_{};
    RecordedFrame frame_{};
    std::vector<Tap> taps_;
    std::vector<Detection> detections_;
    std::vector<ImuSample> imu_;
    RecordingFooter footer_{}, seen_{};
    std::uint32_t frames_read_ = 0;
    std::uint8_t last_gap_ = 0;          // the last record type after the current frame
    bool pending_taps_ = false, done_ = false, failed_ = false, any_frame_ = false;
    std::int64_t last_imu_[2] = {INT64_MIN, INT64_MIN};
};

// Writes a version 2 recording as a stream (manual 40, "Ride recordings"): the producers encode into a bounded queue and never wait for IO,
// a thread of its own writes; what does not fit is dropped and counted in the footer.
class RecordingWriter {
public:
    RecordingWriter() = default;
    ~RecordingWriter();
    RecordingWriter(const RecordingWriter&) = delete;
    RecordingWriter& operator=(const RecordingWriter&) = delete;

    Status open(std::string_view path, const RecordingHeader& header, std::size_t queue_bytes);
    // A frame record's payload (encode_frame_payload) in a buffer the writer hands back for reuse; false: dropped and counted.
    [[nodiscard]] std::vector<std::uint8_t> buffer();
    bool submit_frame(std::vector<std::uint8_t>&& payload, bool image);
    void submit_taps(std::span<const Tap> taps);
    void submit_detections(std::span<const Detection> detections);
    void submit_imu(std::vector<ImuSample>& samples, std::uint64_t dropped);  // takes the samples, leaves samples empty
    void note_dropped(std::uint64_t taps, std::uint64_t detections);  // what a producer dropped before the writer opened

    // The frame thread's one call per frame: the samples, then the frame, one lock, no wake (the writer polls every 10 ms or at a MiB);
    // gives back a buffer for the next payload and leaves samples empty.
    [[nodiscard]] std::vector<std::uint8_t> submit(std::vector<std::uint8_t>&& payload, bool image, std::vector<ImuSample>& samples, std::uint64_t imu_dropped,
                                                   void* sensor_token = nullptr);
    // Resolves a frame's sensor token on the writer thread before the frame is written, its fields patched into the payload.
    using SensorResolver = void (*)(void* user, void* token, CameraSensor* out);
    void set_sensor_resolver(SensorResolver resolver, void* user) noexcept;
    [[nodiscard]] std::uint32_t sensor_tokens() const;  // submitted and not yet resolved
    Status close();  // the footer, then the file closes; Io when a write failed
    [[nodiscard]] CaptureStats stats() const;
    [[nodiscard]] bool is_open() const noexcept { return open_; }

private:
    enum class ItemKind : std::uint8_t { Frame, Taps, Detections, Imu, Stop };
    struct Item {
        ItemKind kind = ItemKind::Frame;
        std::vector<std::uint8_t> bytes;
        std::vector<ImuSample> imu;
        std::vector<Detection> detections;
        std::uint32_t count = 0;
        void* token = nullptr;
        bool image = false;
    };
    void resolve(void* token, std::vector<std::uint8_t>* payload);
    static void run(void* self);
    void loop();
    bool push(Item&& item, std::size_t size);
    bool push_locked(Item&& item, std::size_t size, bool& wake);
    void write_record(RecordKind kind, std::span<const std::uint8_t> payload);
    void flush_gap();
    void flush_out();

    platform::AppendFile file_;
    platform::ThreadHandle thread_{};
    bool open_ = false;
    bool stopping_ = false;  // under mutex_
    SensorResolver resolver_ = nullptr;
    void* resolver_user_ = nullptr;
    std::vector<void*> orphans_;  // tokens of dropped frames, under mutex_
    std::uint32_t tokens_ = 0;    // under mutex_
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Item> queue_;
    std::vector<std::vector<std::uint8_t>> pool_;
    std::size_t queued_bytes_ = 0, queue_limit_ = 0;
    CaptureStats stats_{};  // under mutex_
    // the writer thread's own
    std::vector<std::uint8_t> out_, gap_taps_;
    std::uint32_t gap_tap_count_ = 0;
    std::vector<Detection> gap_detections_;
    std::vector<ImuSample> gap_imu_;
    bool frame_written_ = false, failed_ = false;
    std::int64_t written_time_ = 0;          // the last written frame's timestamp
    std::int64_t written_imu_time_[2] = {};  // the last written motion sample's timestamp per sensor
    std::uint64_t written_frames_ = 0, written_imu_ = 0, written_detections_ = 0, written_bytes_ = 0;
};

// A frame record's payload (version 2): what the writer and the encoder of a whole recording share.
struct FramePayload {
    const Frame* frame = nullptr;
    const ImageView* image = nullptr;  // null: no image; else packed (or halved) from its rows into the payload
    bool half = false;
    std::span<const Plane> planes;
    std::span<const FeaturePoint> points;
    std::span<const AnchorInfo> anchors;
};
void encode_frame_payload(const FramePayload& p, std::vector<std::uint8_t>& out);
// The view's rows halved by a 2 x 2 mean into out ((width / 2) * (height / 2) bytes); false for a view whose rows do not fit its span.
bool halve_luminance(const ImageView& image, std::span<std::uint8_t> out) noexcept;

// A deterministic recording of a camera circling a floor plane with a table plane, feature points and taps (fixtures, probes, CLI).
// Version 2 adds a rotational shake of the camera, the physical pose, exposure and skew, and the motion samples of that camera.
struct SynthesisOptions {
    std::uint32_t frames = 24;
    std::uint32_t image_width = 16, image_height = 12;
    std::uint32_t view_width = 360, view_height = 640;
    std::uint32_t fps = 30;
    std::uint32_t version = kRecordingVersion;
    std::uint32_t imu_hz = 200;         // version 2: accelerometer and gyroscope samples per second each
    std::int64_t imu_offset_ns = 0;     // version 2: the motion samples' clock runs this far ahead of the frames'
    bool images = true;
};
[[nodiscard]] Recording synthesize_recording(const SynthesisOptions& options);

}  // namespace jage::ar
