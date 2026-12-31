#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"

// Photos of the composite as PNG and recordings as MP4 (manual 26, "Photos and recordings"): one interface on every platform. A photo
// is a read-back of the frame; a recording is the platform's hardware encoder, fed by a second swapchain on the encoder's surface.
namespace jage::player::capture {

enum class Status : std::uint8_t {
    Ok,
    Busy,          // a photo waits, or a recording runs or is starting
    Idle,          // no recording to stop
    NoEncoder,     // the platform has no video encoder
    BadRequest,    // an empty or unsafe name, a size or rate out of range
    FileError,     // the file does not open or write
    EncoderError,  // the encoder refused or failed
    NoDevice,      // no graphics device or no swapchain on the encoder's surface
};
[[nodiscard]] std::string_view status_name(Status s) noexcept;

struct RecordingDesc {
    std::string name;                           // a file name below platform::shared_data_path(), or an absolute path
    std::uint32_t width = 1920, height = 1080;  // even, 128 to 4096
    std::uint32_t fps = 30, fps_den = 1;        // fps / fps_den frames a second, 1 to 120; fps_den 1 to 1001 (60000 / 1001: 59.94)
    std::uint32_t bitrate = 0;                  // bits per second; 0: a tenth of a bit per pixel and frame
    bool audio = false;                         // the mixer's output as an AAC track
    bool hud = false;                           // with the screen panels; false: camera background and scene alone
};
// The asked size, rate and bitrate checked: false with the reason.
[[nodiscard]] bool valid(const RecordingDesc& d, std::string& error);
[[nodiscard]] std::uint32_t bitrate_for(const RecordingDesc& d) noexcept;
// Frame slot m of a rate fps / den starts at floor(m den 10^9 / fps) ns; the slot a time falls in, exact over int64 ns.
[[nodiscard]] std::int64_t slot_time_ns(std::uint64_t m, std::uint32_t fps, std::uint32_t den) noexcept;
[[nodiscard]] std::uint64_t slot_at(std::int64_t t_ns, std::uint32_t fps, std::uint32_t den) noexcept;

enum class EventKind : std::uint8_t { PhotoWritten = 1, PhotoFailed = 2, RecordingStarted = 3, RecordingFinished = 4, RecordingFailed = 5 };
struct Event {
    EventKind kind = EventKind::PhotoWritten;
    std::string path;
    std::string detail;  // a failure's reason
};

// The mixer's output a recording with sound takes; 0: none.
struct AudioFormat {
    std::uint32_t rate = 0, channels = 0;
};

// A platform's video encoder: the frames arrive through `surface()`, which the host's second swapchain presents into.
class Encoder {
public:
    virtual ~Encoder() = default;
    // Opens the file and the codecs; timestamps are monotonic ns from `clock_base_ns` on. `taken`: what the encoder took within its limits.
    [[nodiscard]] virtual Status open(const std::string& path, const RecordingDesc& desc, const AudioFormat& audio, std::int64_t clock_base_ns, RecordingDesc& taken, std::string& error) = 0;
    // The window or frame sink the swapchain presents into; empty for an encoder that takes no pixels (the tests' stand-in).
    [[nodiscard]] virtual platform::NativeSurface surface() const noexcept = 0;
    // The frame presented last: its timestamp after the first frame, the paused time so far, whether the swapchain stamped it on the image.
    virtual void frame(std::int64_t pts_ns, std::int64_t paused_ns, bool stamped) = 0;
    // Interleaved samples of the mixer's output, the first at `pts_ns` after the base.
    virtual void audio(std::span<const float> samples, std::uint32_t rate, std::uint32_t channels, std::int64_t pts_ns) = 0;
    // Encoded output into the file; a failure ends the recording.
    [[nodiscard]] virtual Status poll(std::string& error) = 0;
    // End of stream on every track, the rest drained, the file finished and closed; the surface stays valid until the encoder goes.
    [[nodiscard]] virtual Status finish(std::string& error) = 0;
};
using EncoderFactory = std::function<std::unique_ptr<Encoder>()>;
inline constexpr int kAndroidEncoderMinApi = 26;
// Returns false with "recording needs Android 8.0" when `api_level` is below kAndroidEncoderMinApi.
[[nodiscard]] bool android_encoder_supported(int api_level, std::string& error);
// Reason recording is unavailable for the given platform/API level, or empty when an encoder is supported.
[[nodiscard]] std::string_view no_encoder_message_for(bool android, int api_level) noexcept;
// Reason recording is unavailable on this platform/API level.
[[nodiscard]] std::string_view no_encoder_message() noexcept;
// Wraps an encoder so open() refuses below kAndroidEncoderMinApi before creating any file or codec.
[[nodiscard]] std::unique_ptr<Encoder> guard_android_encoder_api(int api_level, std::unique_ptr<Encoder> inner);
// Android's MediaCodec with an input surface and MediaMuxer, macOS's VideoToolbox through AVAssetWriter; null where the platform has none.
[[nodiscard]] std::unique_ptr<Encoder> create_platform_encoder();
// The tests' factory when one is set, else the platform's.
[[nodiscard]] std::unique_ptr<Encoder> make_encoder();

enum class State : std::uint8_t { Idle, Recording, Paused };
[[nodiscard]] std::string_view state_name(State s) noexcept;

struct RecorderStats {
    std::uint64_t frames = 0;         // frames sent to the encoder
    std::uint64_t missed = 0;         // frame slots of the asked rate no frame came in
    std::uint64_t audio_samples = 0;  // sample frames sent
    std::int64_t paused_ns = 0;       // time left out of the timestamps
    std::int64_t last_pts_ns = -1;
};

// When sample frame `samples` plays at `rate`, in exact nanoseconds; the product samples * 10^9 is never formed.
[[nodiscard]] std::int64_t sample_time_ns(std::uint64_t samples, std::uint32_t rate) noexcept;

// The recording's state machine on the frame clock: one frame per slot of the asked rate, paused time left out of the timestamps.
class Recorder {
public:
    Recorder() = default;
    ~Recorder();
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    // Opens `encoder` on `path`; `now_ns` is the frame clock's start. Busy while one runs.
    [[nodiscard]] Status start(std::unique_ptr<Encoder> encoder, const std::string& path, const RecordingDesc& desc, const AudioFormat& audio, std::int64_t now_ns, std::string& error);
    // Whether the frame at `now_ns` goes to the encoder, and its timestamp: the slot it falls in, counted from the first frame asked.
    [[nodiscard]] bool frame_due(std::int64_t now_ns, std::int64_t& pts_ns);
    // The due frame went into the encoder's surface (`stamped`: with its timestamp on the image).
    void frame_sent(std::int64_t pts_ns, bool stamped);
    // The due frame found no image on the encoder's surface: its slot counts as missed.
    void slot_dropped() noexcept;
    void pause(std::int64_t now_ns);
    void resume(std::int64_t now_ns);
    // The mixer's output; dropped before the first frame and while paused.
    void audio(std::span<const float> samples, std::uint32_t rate, std::uint32_t channels);
    // The encoder's output into the file; a failure finishes what it can and leaves the recorder idle.
    [[nodiscard]] Status poll(std::string& error);
    [[nodiscard]] Status stop(std::string& error);
    // A stop that hands the encoder over to finish elsewhere (end of stream and the file), the recorder idle at once.
    [[nodiscard]] std::unique_ptr<Encoder> end();
    // The encoder a stop or a failure finished, kept until the swapchain on its surface is gone; then the host lets it go.
    void release() noexcept { retired_.reset(); }

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] const RecordingDesc& taken() const noexcept { return taken_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] const Encoder* encoder() const noexcept { return encoder_.get(); }
    [[nodiscard]] std::int64_t clock_base() const noexcept { return start_ns_; }
    [[nodiscard]] RecorderStats stats() const noexcept { return stats_; }

private:
    std::unique_ptr<Encoder> encoder_, retired_;
    RecordingDesc taken_;
    std::string path_;
    State state_ = State::Idle;
    std::int64_t open_ns_ = 0, start_ns_ = 0, paused_since_ = 0;  // start_ns_: the first frame's time
    bool started_ = false, resumed_ = false;
    std::int64_t epoch_ns_ = 0, epoch_slot_ = 0;  // the slots count from here: the first frame, then the first after each pause
    std::int64_t last_slot_ = -1;
    RecorderStats stats_;
};

// Requests of game code, input scripts and the command line, any thread; the host carries them out at its next frame.
[[nodiscard]] Status request_photo(std::string_view name, bool hud);
[[nodiscard]] Status start_recording(const RecordingDesc& desc, std::string* error = nullptr);
[[nodiscard]] Status stop_recording();
[[nodiscard]] bool recording() noexcept;  // asked for or running
[[nodiscard]] State recording_state() noexcept;
[[nodiscard]] RecorderStats recording_stats() noexcept;
[[nodiscard]] RecordingDesc recording_desc() noexcept;  // what the encoder took
// The oldest event, taken.
[[nodiscard]] bool take_event(Event& out);
// A name below platform::shared_data_path(), an absolute path as it is; empty for an empty name, a control character or a ".." part.
[[nodiscard]] std::string resolve(std::string_view name);
// Checks a recording path: name rules, .mp4 ending, encoder availability and (when `check_filesystem`) folder creation and writability.
[[nodiscard]] Status validate_record_path(std::string_view given, std::string_view option, bool check_filesystem, std::string& resolved_out, std::string& error);
// Tests: a stand-in encoder for every platform; empty: the platform's.
void set_encoder_factory(EncoderFactory factory);
[[nodiscard]] bool has_encoder();

// The host's side, main thread.
struct PhotoRequest {
    std::string path;
    bool hud = true;
};
[[nodiscard]] bool take_photo(PhotoRequest& out);
[[nodiscard]] bool photo_requested();  // a photo waits to be taken
// A job encodes the RGBA8 rows (top-down) as PNG and writes them, then posts PhotoWritten or PhotoFailed.
void write_photo(const PhotoRequest& request, std::vector<std::uint8_t> rgba, std::uint32_t width, std::uint32_t height);
void wait_photos();
void post_event(Event e);
[[nodiscard]] bool take_start(RecordingDesc& out);
[[nodiscard]] bool take_stop();
// The recorder the host drives; lock it for every call.
struct RecorderLock {
    RecorderLock();
    ~RecorderLock();
    RecorderLock(const RecorderLock&) = delete;
    RecorderLock& operator=(const RecorderLock&) = delete;
    Recorder& recorder;
};

}  // namespace jage::player::capture
