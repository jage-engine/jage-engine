#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Phone AR (manual 40): one session interface over a device backend, a null backend replaying a recording, and the ECS side.
// Right-handed, +y up, cameras look along -z, metres, quaternions x y z w, column-major, clip depth 0..1, screen origin top-left.
namespace jage::ar {

using scene::Mat4;
using schema::Quat;
using schema::Vec2;
using schema::Vec3;
using schema::Vec4;

enum class BackendKind : std::uint8_t { Auto = 0, Null = 1, ArCore = 2, ArKit = 3 };
enum class SessionState : std::uint8_t { Closed = 0, Paused = 1, Running = 2, Finished = 3, Failed = 4 };
enum class TrackingState : std::uint8_t { Tracking = 0, Paused = 1, Stopped = 2 };
enum class TrackingFailure : std::uint8_t { None = 0, BadState = 1, InsufficientLight = 2, ExcessiveMotion = 3, InsufficientFeatures = 4, CameraUnavailable = 5 };
enum class Facing : std::uint8_t { Back = 0, Front = 1 };
enum class FocusMode : std::uint8_t { Auto = 0, Fixed = 1 };
// Which of a config's sizes a camera request's width and height are compared with.
enum class CameraMatch : std::uint8_t { Texture = 0, Image = 1 };
enum class LightMode : std::uint8_t { Disabled = 0, AmbientIntensity = 1 };
enum class PlaneType : std::uint8_t { HorizontalUp = 0, HorizontalDown = 1, Vertical = 2 };
enum class HitKind : std::uint8_t { Plane = 0, Point = 1 };
enum class ThermalStatus : std::uint8_t { None = 0, Light = 1, Moderate = 2, Severe = 3, Critical = 4, Emergency = 5, Shutdown = 6, Unknown = 7 };

enum class Status : std::uint8_t {
    Ok = 0,
    Unsupported,        // the backend or the build has no such function
    NotOpen,            // no session
    NotPaused,          // the call needs a paused session
    NotRunning,         // the call needs a running session
    NotTracking,        // the camera does not track
    InvalidArgument,
    NotFound,           // no anchor, plane or config of that id
    Io,                 // a file could not be read or written
    Corrupt,            // a recording's bytes are malformed
    ResourceExhausted,  // too many anchors
    Pending,            // the device is not ready: the AR services install or the availability check runs; open again at the next step
};
[[nodiscard]] std::string_view status_name(Status s) noexcept;
// The text ARCore's user privacy requirements ask an app on the ARCore backend to show on its main menu or notice screen (manual 40, "ARCore's terms").
inline constexpr std::string_view kArCoreNotice = "This application runs on Google Play Services for AR (ARCore), which is provided by Google and governed by the Google Privacy Policy.";
[[nodiscard]] std::string_view backend_name(BackendKind k) noexcept;

// A rigid transform from a local space into the AR world.
struct Pose {
    Vec3 position{};
    Quat rotation{};
    friend bool operator==(const Pose& a, const Pose& b) noexcept {
        return a.position.x == b.position.x && a.position.y == b.position.y && a.position.z == b.position.z && a.rotation.x == b.rotation.x &&
               a.rotation.y == b.rotation.y && a.rotation.z == b.rotation.z && a.rotation.w == b.rotation.w;
    }
};
[[nodiscard]] Pose compose(const Pose& a, const Pose& b) noexcept;     // a after b: a.apply(b.apply(p))
[[nodiscard]] Pose inverse(const Pose& p) noexcept;
[[nodiscard]] Vec3 apply(const Pose& p, Vec3 v) noexcept;
[[nodiscard]] Vec3 rotate(Quat q, Vec3 v) noexcept;

// The projection's near/far independent part: clip x = scale_x * x + offset_x * z, clip y likewise, clip w = -z.
struct Lens {
    float scale_x = 1, scale_y = 1, offset_x = 0, offset_y = 0;
    friend bool operator==(const Lens&, const Lens&) = default;
};
[[nodiscard]] Mat4 projection(const Lens& lens, float near_plane, float far_plane) noexcept;  // public clip depth, near 0 and far 1
[[nodiscard]] Lens lens_from_gl(std::span<const float, 16> gl) noexcept;  // ARCore's column-major OpenGL matrix
[[nodiscard]] float vertical_fov_degrees(const Lens& lens) noexcept;

struct CameraConfig {
    std::uint32_t image_width = 0, image_height = 0;      // the CPU image
    std::uint32_t texture_width = 0, texture_height = 0;  // the GPU image
    std::uint32_t min_fps = 0, max_fps = 0;
    Facing facing = Facing::Back;
    bool stabilization = false;  // the backend offers electronic image stabilisation with this config
    friend bool operator==(const CameraConfig&, const CameraConfig&) = default;
};
// What the game asks for; the backend picks the supported config closest to it.
struct CameraRequest {
    std::uint32_t width = 1920, height = 1080;
    std::uint32_t target_fps = 30;  // 30 or 60
    Facing facing = Facing::Back;
    CameraMatch match = CameraMatch::Texture;
    friend bool operator==(const CameraRequest&, const CameraRequest&) = default;
};
[[nodiscard]] std::size_t pick_camera_config(std::span<const CameraConfig> configs, const CameraRequest& request) noexcept;  // index; size when empty

struct Recording;

struct SessionConfig {
    BackendKind backend = BackendKind::Auto;
    std::string recording;           // the null backend's recording file
    std::shared_ptr<const Recording> data;  // a recording in memory, taken before the file
    bool loop = false;               // the null backend starts over at the end
    CameraRequest camera{};
    bool plane_detection = true;     // horizontal planes
    LightMode light = LightMode::AmbientIntensity;
    bool cpu_image = true;
    FocusMode focus = FocusMode::Auto;
    std::int64_t max_exposure_ns = 0;  // 0: uncapped auto-exposure; positive: maximum shutter duration in ns
};

// Exposure-cap and auto-exposure telemetry (manual 40, "Exposure cap"); cap_supported false where the camera cannot cap shutter duration.
struct CameraExposure {
    bool cap_supported = false;
    std::int64_t requested_max_ns = 0;
    std::int64_t applied_max_ns = 0;
    std::int64_t min_ns = 0;
    std::int64_t max_ns = 0;
    std::int64_t last_exposure_ns = 0;
    float iso = 0.0f;
    float max_iso = 0.0f;
    float exposure_offset = 0.0f;
};

// What the camera did with the focus on the latest frame, from the image's metadata (ARCore); valid false where a backend has none.
struct CameraFocus {
    bool valid = false;
    std::uint8_t autofocus = 0;  // the camera's ACAMERA_CONTROL_AF_MODE: 0 off, 1 auto, 2 macro, 3 continuous video, 4 continuous picture, 5 edof
    float diopters = 0;          // the lens's focus distance, 0 at infinity
};

// Pixels of the unrotated CPU image, origin top-left, x right, y down.
struct Intrinsics {
    float fx = 0, fy = 0, cx = 0, cy = 0;
    std::uint32_t width = 0, height = 0;
    friend bool operator==(const Intrinsics&, const Intrinsics&) = default;
};
// The intrinsics for an image of width x height: as they are when their size is that, else scaled to it.
[[nodiscard]] Intrinsics scaled_intrinsics(const Intrinsics& k, std::uint32_t width, std::uint32_t height) noexcept;

// Gamma space, as the camera image: intensity 0..1, colour correction per channel with green 1.
struct LightEstimate {
    bool valid = false;
    float intensity = 0;
    Vec3 correction{1, 1, 1};
};

// From the platform, not from the AR backend: headroom 1 is severe throttling, NaN unknown.
struct Thermal {
    ThermalStatus status = ThermalStatus::Unknown;
    float headroom = 0;
};
using ThermalSource = Thermal (*)();
void set_thermal_source(ThermalSource source) noexcept;  // the platform layer installs its reader; null: unknown
[[nodiscard]] Thermal platform_thermal() noexcept;

// The camera image as the view's background (manual 40, "Camera background"): the image's size and where the view's corners lie in it.
struct Background {
    bool valid = false;                   // the frame has a camera image to draw
    std::uint32_t width = 0, height = 0;  // the image's: the GPU buffer's on a device, the recorded image's in a replay
    std::uint32_t format = 0;             // the buffer's AHARDWAREBUFFER_FORMAT_* on Android; 0 for a recorded luminance image
    Vec2 uv[4]{};                         // texture coordinates (origin the image's first row) of the view's top-left, top-right, bottom-left, bottom-right
    std::uint64_t buffer = 0;             // the backend's number of the GPU buffer (1 and up per session); 0 for a recorded image
    std::uint32_t epoch = 0;              // changes when the backend lets its buffers go (pause, camera change, close)
};
// The corners' texture coordinates of an image in sensor orientation shown upright and cropped to fill a view at display rotation 0 to 3
// (Android's Surface.ROTATION_*): a back camera turns its image (1 - rotation) quarter turns clockwise, a front camera (3 + rotation) and mirrors it.
void background_uvs(std::uint32_t rotation, std::uint32_t view_width, std::uint32_t view_height, std::uint32_t image_width, std::uint32_t image_height, Facing facing,
                    Vec2 (&uv)[4]) noexcept;
// The lens that shows what the corners show: the image's intrinsics (of the image the corners lie in) seen through the view's crop and turn.
// False when the corners mirror the image (a front camera), which no lens gives.
[[nodiscard]] bool lens_from_corners(const Intrinsics& image, const Vec2 (&uv)[4], Lens& out) noexcept;

// What the camera says of one image besides the pose the renderer takes (manual 40, "Ride recordings"); `present` names the fields read.
inline constexpr std::uint8_t kSensorPose = 1, kSensorExposure = 2, kSensorSkew = 4;
struct CameraSensor {
    std::uint8_t present = 0;
    Pose physical{};                       // the sensor's pose at the centre of exposure of the image's centre row (ArCamera_getPose)
    std::int64_t exposure_ns = 0;          // ACAMERA_SENSOR_EXPOSURE_TIME
    std::int64_t rolling_shutter_skew_ns = 0;  // ACAMERA_SENSOR_ROLLING_SHUTTER_SKEW: first row's start to last row's start
};

struct Frame {
    std::uint64_t index = 0;        // 0 before the first update with an image
    std::int64_t timestamp_ns = 0;  // the image's capture time on the backend's clock
    bool new_image = false;         // this update brought a new camera image
    TrackingState tracking = TrackingState::Stopped;
    TrackingFailure failure = TrackingFailure::None;
    Pose camera{};                  // the display-oriented camera pose in the AR world
    Lens lens{};
    Intrinsics intrinsics{};
    Intrinsics texture_intrinsics{};  // the background image's (the GPU image's on a device, the recorded image's in a replay)
    LightEstimate light{};
    Thermal thermal{};
    std::uint32_t view_width = 0, view_height = 0;
    Background background{};        // of the same image as the pose and the lens
    CameraSensor sensor{};          // a device backend reads it while a capture runs; a replay gives the recorded one
};

// One motion sensor sample on the sensor's own clock (Android: elapsedRealtimeNanos), in the device's sensor axes.
enum class ImuKind : std::uint8_t { Accelerometer = 0, Gyroscope = 1 };
struct ImuSample {
    ImuKind kind = ImuKind::Accelerometer;
    std::int64_t timestamp_ns = 0;
    Vec3 value{};  // m/s^2 (gravity included) or rad/s
};

// A marker a detector found in a frame's CPU image: id, the four corners in image pixels, hamming distance and decision margin.
struct Detection {
    std::int64_t frame_timestamp_ns = 0;  // the frame whose image it was found in
    std::uint32_t id = 0;
    std::uint8_t hamming = 0;
    float margin = 0;
    Vec2 corners[4]{};
};

// What a capture stores of each frame's image: none, the luminance plane, or its half size (2 x 2 mean); `every` takes every k-th frame's.
enum class CaptureImages : std::uint8_t { None = 0, Full = 1, Half = 2 };
struct CaptureOptions {
    CaptureImages images = CaptureImages::Full;
    std::uint32_t every = 1;
    bool imu = true;                              // a device backend's motion sensors on their own thread while the capture runs
    bool mapping = false;                         // only what jage ar map build reads: frames and detections, no images, planes, points, anchors, motion or taps
    std::size_t queue_bytes = std::size_t{64} << 20;  // past this the writer is behind and a frame is dropped and counted
};
struct CaptureStats {
    std::uint64_t frames = 0, frames_dropped = 0, images = 0;
    std::uint64_t imu = 0, imu_dropped = 0, detections = 0, detections_dropped = 0, taps_dropped = 0;
    std::uint64_t bytes = 0;            // written to the file so far
    std::uint64_t accelerometer = 0, gyroscope = 0;  // samples the sensor thread delivered
    std::uint32_t imu_period_us = 0;    // the sampling period the sensors were asked for, 0 without a sensor thread
    std::uint64_t frame_thread_ns = 0, frame_thread_max_ns = 0;  // the capture's own time on the frame thread, summed and the largest
    std::uint32_t frame_thread_median_ns = 0, frame_thread_p99_ns = 0;
    bool io_failed = false;
};

// The platform's motion sensors (manual 40, "Ride recordings"): the Android layer installs one at static initialisation.
using ImuSink = void (*)(std::span<const ImuSample> samples, void* user);
struct ImuSource {
    bool (*start)(ImuSink sink, void* user, std::uint32_t& period_us) = nullptr;  // false: no sensors; sink is called on the sensor thread
    void (*stop)() = nullptr;                                                      // returns when the sensor thread ended
};
void set_imu_source(const ImuSource* source) noexcept;
[[nodiscard]] const ImuSource* imu_source() noexcept;

struct Plane {
    std::uint64_t id = 0;
    PlaneType type = PlaneType::HorizontalUp;
    TrackingState tracking = TrackingState::Tracking;
    std::uint64_t subsumed_by = 0;  // the plane that absorbed this one; 0 none
    Pose center{};                  // +y is the plane's normal
    float extent_x = 0, extent_z = 0;
    std::vector<Vec2> polygon;      // convex, x and z in the centre's space
};

struct FeaturePoint {
    std::uint32_t id = 0;
    Vec3 position{};
    float confidence = 0;
};

// Where the frame's camera pose and a lens put a world point in the view, in pixels from the top-left; false behind the camera.
[[nodiscard]] bool view_pixel(const Frame& frame, const Lens& lens, Vec3 world, Vec2& out) noexcept;
// The largest distance in view pixels between where the frame's lens puts a point and where the camera image shows it (the lens of the
// texture intrinsics through the background's corners); NaN without a background, a point in front of the camera or such a lens.
[[nodiscard]] float reprojection_error(const Frame& frame, std::span<const FeaturePoint> points) noexcept;

// A hit's pose: +y the surface normal (up for a point), +x across the ray, +z back towards the ray's origin.
struct Hit {
    HitKind kind = HitKind::Plane;
    std::uint64_t trackable = 0;  // the plane's id, or the point's id (0 on ARCore, which names no point of a hit)
    Pose pose{};
    float distance = 0;           // metres from the camera
};

struct AnchorInfo {
    std::uint64_t id = 0;
    Pose pose{};
    TrackingState tracking = TrackingState::Stopped;
    std::uint64_t trackable = 0;  // the plane it rides on; 0 a free anchor
};

// The frame's luminance (Y) plane in place, one byte per pixel, row y at luminance[y * row_stride]. Valid until the session's next
// update, pause or close: read it on the thread that drives the session, or copy it with Session::copy_camera_image from any thread.
struct ImageView {
    std::uint32_t width = 0, height = 0;
    std::int64_t timestamp_ns = 0;
    std::span<const std::uint8_t> luminance;  // (height - 1) * row_stride + width bytes or more
    Intrinsics intrinsics{};                  // of this image's size
    std::uint32_t row_stride = 0;             // width or more
};
// The plane's rows packed into out (width * height bytes); false for a view whose rows do not fit its span.
bool pack_luminance(const ImageView& image, std::span<std::uint8_t> out) noexcept;
[[nodiscard]] double luminance_mean(const ImageView& image) noexcept;

// The frame's camera image for the GPU: an AHardwareBuffer on Android, held by the backend until it lets its buffers go
// (Background::epoch changes); the null backend's is the recorded luminance image, valid until the session's next update.
struct PlatformImage {
    void* handle = nullptr;
    std::uint32_t width = 0, height = 0;
    std::uint32_t format = 0;                 // AHARDWAREBUFFER_FORMAT_*; 0 for a luminance image
    std::uint64_t buffer = 0;                 // Background::buffer
    std::uint32_t epoch = 0;                  // Background::epoch
    std::span<const std::uint8_t> luminance;  // one byte per pixel, packed (the null backend's)
};
// The GPU buffers a device backend holds (manual 40, "Camera background"): every acquire is released at a pause, a camera change and the close.
struct BufferStats {
    std::uint64_t acquired = 0, released = 0;
    std::uint32_t held = 0;
    std::uint32_t epoch = 0;
};

class Backend;
struct Recorder;

class Session {
public:
    Session();
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Creates the backend; the session starts paused.
    Status open(const SessionConfig& config);
    void close();
    Status resume();
    Status pause();
    [[nodiscard]] SessionState state() const noexcept { return state_.load(std::memory_order_acquire); }
    [[nodiscard]] const SessionConfig& config() const noexcept JAGE_LIFETIMEBOUND { return config_; }
    [[nodiscard]] BackendKind backend() const noexcept { return kind_; }

    [[nodiscard]] std::vector<CameraConfig> camera_configs() const;
    [[nodiscard]] CameraConfig camera_config() const noexcept { return camera_; }
    Status set_camera(const CameraRequest& request);  // paused only
    Status set_focus(FocusMode mode);                 // any state; the backend reconfigures
    [[nodiscard]] CameraFocus camera_focus();
    Status set_max_exposure_ns(std::int64_t ns);      // any state; <= 0 resets to uncapped auto-exposure
    [[nodiscard]] CameraExposure camera_exposure() const;
    void set_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height);

    // One update per frame of the caller; clock_ns is the caller's monotonic time, which the null backend plays the recording against.
    Status update(std::int64_t clock_ns);
    [[nodiscard]] const Frame& frame() const noexcept JAGE_LIFETIMEBOUND { return frame_; }
    [[nodiscard]] Mat4 projection(float near_plane, float far_plane) const noexcept { return ar::projection(frame_.lens, near_plane, far_plane); }
    Status camera_image(ImageView& out) const;
    // The image's rows packed into out (width * height bytes, empty: info only) and its size, timestamp and intrinsics in info,
    // safe from any thread while the session is open (C#'s Ar.TryCameraImage); InvalidArgument when out is too small.
    Status copy_camera_image(std::span<std::uint8_t> out, ImageView& info) const;
    Status camera_texture(PlatformImage& out) const;
    [[nodiscard]] BufferStats buffer_stats() const;  // after close: the closed backend's final counts
    [[nodiscard]] std::span<const Plane> planes() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::span<const FeaturePoint> points() const noexcept JAGE_LIFETIMEBOUND;
    Status hit_test(Vec2 screen, std::vector<Hit>& out);
    Status create_anchor(const Pose& pose, std::uint64_t trackable, std::uint64_t& id);
    Status anchor(std::uint64_t id, AnchorInfo& out) const;
    Status remove_anchor(std::uint64_t id);
    [[nodiscard]] std::vector<AnchorInfo> anchors() const;

    // Streams what the session sees into JAGE's recording format (manual 40, "Ride recordings"), whatever the backend: a writer thread does
    // the IO, the frame thread only encodes into a bounded queue and counts what does not fit as dropped.
    Status start_capture(std::string_view path, const CaptureOptions& options = {});
    Status stop_capture(CaptureStats* stats = nullptr);
    [[nodiscard]] bool capturing() const noexcept { return recorder_ != nullptr; }
    [[nodiscard]] CaptureStats capture_stats() const;
    // From any thread (a detector's): written after the frame the writer holds, with the frame's timestamp in each.
    Status capture_detections(std::span<const Detection> detections);
    // The camera video as an MP4 file through the device backend's own recording.
    Status start_video(std::string_view path);
    Status stop_video();

    // A marker tracker's: the device backend reads the sensor pose of every frame while one or more ask (a capture asks as well).
    void request_sensor_pose(bool on);
    // A replay's recorded detections stored after the frames shown since the last call.
    void recorded_detections(std::vector<Detection>& out);

    // XXH64 over the frame, the planes, the points and the anchors: equal on every replay of the same recording.
    [[nodiscard]] std::uint64_t state_hash() const;

private:
    SessionConfig config_{};
    BackendKind kind_ = BackendKind::Null;
    std::atomic<SessionState> state_{SessionState::Closed};  // read by any thread (copy_camera_image's callers)
    CameraConfig camera_{};
    Frame frame_{};
    std::unique_ptr<Backend> backend_;
    std::unique_ptr<Recorder> recorder_;
    void capture();
    void stop_imu(Recorder& r);
    mutable std::mutex backend_lock_;  // the backend's life and its updates against copy_camera_image
    std::mutex capture_lock_;          // the recorder's life and the writer's opening against capture_detections
    BufferStats closed_buffers_{};     // the last backend's, read at its close
    std::uint32_t pose_users_ = 0;     // a capture and marker trackers that need Frame::sensor's pose
};

[[nodiscard]] std::uint64_t frame_hash(const Frame& f) noexcept;

// The ECS side: a world's session is driven by its ArSession entity (manual 40, "Components").
struct ArSession {
    BackendKind backend = BackendKind::Auto;
    schema::StringId recording{};
    bool loop = false;
    bool paused = false;
    std::uint32_t camera_width = 1920, camera_height = 1080, target_fps = 30;
    Facing facing = Facing::Back;
    CameraMatch camera_match = CameraMatch::Texture;
    FocusMode focus = FocusMode::Auto;
    float max_exposure_ms = 0.0f;                         // 0: uncapped auto-exposure; applied live without reopening the session
    bool plane_detection = true;
    LightMode light = LightMode::AmbientIntensity;
    bool cpu_image = true;
    SessionState state = SessionState::Closed;            // written by the system
    TrackingState tracking = TrackingState::Stopped;      // written by the system
    TrackingFailure failure = TrackingFailure::None;      // written by the system
    std::uint64_t frame = 0;                              // written by the system
    std::int64_t timestamp_ns = 0;                        // written by the system
    std::uint32_t image_width = 0, image_height = 0;      // written by the system
    std::uint32_t min_fps = 0, max_fps = 0;               // written by the system
    ThermalStatus thermal = ThermalStatus::Unknown;       // written by the system
    float thermal_headroom = 0;                           // written by the system
};

struct ArCamera {
    float near_plane = 0.05f;
    float far_plane = 100;
    bool background = true;                               // the camera image behind the scene (manual 40, "Camera background")
    bool light_estimate = true;                           // the frame's light estimate scales the scene's main light and ambient
    Vec4 lens{1, 1, 0, 0};                                // written by the system: scale x, scale y, offset x, offset y
    std::uint64_t frame = 0;                              // written by the system: the frame whose pose and lens the camera has
    TrackingState tracking = TrackingState::Stopped;      // written by the system
};

struct ArAnchor {
    std::uint64_t anchor = 0;                             // the session's anchor id; set by anchor_entity
    std::uint64_t trackable = 0;                          // the plane it rides on; 0 free
    TrackingState tracking = TrackingState::Stopped;      // written by the system
};

void link_ar_components() noexcept;
[[nodiscard]] Session* session_of(ecs::World& world JAGE_LIFETIMEBOUND);  // null while the world has no open session
// Anchors an entity: a session anchor at the pose (riding on the trackable when not 0), the ArAnchor component and its Transform.
Status anchor_entity(ecs::World& world, ecs::Entity entity, const Pose& pose, std::uint64_t trackable);
Status release_anchor(ecs::World& world, ecs::Entity entity);
// Sets the open session's exposure cap in ms (0 uncapped) and updates the owner ArSession::max_exposure_ms on Status::Ok.
Status set_max_exposure_ms(ecs::World& world, float max_exposure_ms);
void release(ecs::World& world);  // drops the world's session

}  // namespace jage::ar

JAGE_SCHEMA_TRAITS_NAMED(jage::ar::ArSession, "ArSession");
JAGE_SCHEMA_TRAITS_NAMED(jage::ar::ArCamera, "ArCamera");
JAGE_SCHEMA_TRAITS_NAMED(jage::ar::ArAnchor, "ArAnchor");

JAGE_FP_STRICT_END
