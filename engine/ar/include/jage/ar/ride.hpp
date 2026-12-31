#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ar/recording.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Synthetic rides and added shake (manual 40, "Synthetic rides and added shake"): printed markers painted along a route into a recording.
namespace jage::ar {

// A marker's printed picture, grey levels, rows top-down; its black square is the bounding box of the pixels darker than 128.
struct MarkerBitmap {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> pixels;
};
// The engine's own test picture for an id: 10 x 10 modules, a white rim, a black border and 6 x 6 bits of the id's hash (not a tag family).
[[nodiscard]] MarkerBitmap marker_pattern(std::uint32_t id);
// The black square's bounding box in the bitmap's pixels; false when no pixel is darker than 128.
bool black_square(const MarkerBitmap& bitmap, std::uint32_t& x0, std::uint32_t& y0, std::uint32_t& x1, std::uint32_t& y1) noexcept;

// A printed marker in the world: size is the black square's edge in metres; the pose's +z faces the viewer, +y is the print's up.
struct MarkerPlacement {
    std::uint32_t id = 0;
    float size = 0.15f;
    Pose pose{};
};
// The black square's corners in a camera image: bottom-left, bottom-right, top-right, top-left as seen from the front (AprilTag's order);
// false when a corner is behind the camera.
bool marker_corners(const MarkerPlacement& marker, const Pose& sensor, const Intrinsics& intrinsics, Vec2 (&out)[4]) noexcept;
// The marker list as JSON ({"markers": [{"id", "size", "position", "rotation"}]}) and back.
[[nodiscard]] std::string marker_list_json(std::span<const MarkerPlacement> markers);
Status parse_marker_list(std::string_view json, std::vector<MarkerPlacement>& out, std::string& error);

// Rotational shake of the sensor camera: tones (rotation vector amplitudes in radians) or a rotation track made from a gyroscope recording.
struct ShakeTone {
    float hz = 0;
    Vec3 amplitude{};  // radians about the sensor camera's x (right), y (up) and z (back)
    float phase = 0;
};
struct Shake {
    std::vector<ShakeTone> tones;
    std::vector<std::int64_t> track_ns;  // the track's times from its start; replaces the tones when it has two or more, looped over its length
    std::vector<Vec3> track;             // rotation vectors of the sensor camera at those times
    float scale = 1;
};
// The track of a recorded gyroscope (the device's axes, a back camera a quarter turn from the portrait display): the rate minus its
// centred 1 s mean, integrated, so the ride's turns leave and its vibration stays.
[[nodiscard]] Shake shake_from_gyro(std::span<const ImuSample> samples);
// The vehicle tones the synthetic ride uses by default (manual 40): 0.004 to 0.008 rad between 2.3 and 21 Hz.
[[nodiscard]] Shake default_shake();
// The shake's rotation of the sensor camera at t seconds from the ride's start; identity without tones and track.
[[nodiscard]] Quat shake_rotation(const Shake& shake, double t) noexcept;

// ARCore's world against the route frame (manual 40, "Marker map and localisation"): what a ride's recorded poses carry beside the truth.
// What the readers of marker lists, maps and ride truth accept: an edge from 1 mm to 100 m, coordinates within 1000 km, at most 4096 markers.
inline constexpr double kMinMarkerSize = 0.001, kMaxMarkerSize = 100, kMaxCoordinate = 1e6;
inline constexpr std::size_t kMaxListedMarkers = 4096;
// A jump is a tilt by pitch about +x through pivot, a turn by yaw about +y, then a shift, applied to the world at its time; ARCore knows a
// known one and moves its anchors with it.
struct RideJump {
    float at = 0;       // seconds from the ride's start
    Vec3 offset{};      // metres
    float yaw = 0;      // degrees
    bool known = true;  // false: unseen error like drift, the anchors stay
    float pitch = 0;    // degrees: a gravity refinement
    Vec3 pivot{};       // the world point the tilt turns about
};
struct RideLoss {
    float from = 0, to = 0;  // seconds: tracking paused for excessive motion
    float anchors_to = 0;    // above to: the recorded anchor stays paused until then while the camera tracks again
};
struct RideWorld {
    Vec3 drift{};              // unseen error in metres per second
    float drift_yaw = 0;       // degrees per second about the route origin
    std::vector<RideJump> jumps;
    std::vector<RideLoss> lost;
    float pose_noise_m = 0;    // per-frame noise of the recorded pose, per axis
    float pose_noise_deg = 0;
    float detection_noise_px = 0;  // per corner coordinate of the truth detections
};

struct RideOptions {
    std::uint32_t frames = 600;
    std::uint32_t fps = 30;
    std::uint32_t image_width = 1280, image_height = 720;
    float focal = 0.75f;               // fx = fy = focal * image width
    std::uint32_t view_width = 1080, view_height = 2400;
    float speed = 3.5f;                // metres per second along -z
    std::vector<float> travel;         // pairs of seconds and metres along -z, linear between them and held after the last: stops and roll-backs; empty: speed
    float height = 1.2f;               // the camera above the track
    float yaw = 20;                    // degrees to the right of the travel direction
    float pitch = 0;                   // degrees up
    std::int64_t exposure_ns = 8000000;
    std::int64_t rolling_shutter_ns = 0;  // first row to last row; each truth corner is placed at its row's time
    std::uint32_t time_samples = 0;    // instants over the exposure; 0: one per millisecond, at most 16
    std::uint32_t supersample = 16;    // samples per axis in a pixel a marker edge crosses
    std::uint8_t background = 160;
    std::uint8_t noise = 0;            // uniform sensor noise of +-noise grey levels, the same on every replay
    std::uint32_t imu_hz = 200;
    std::vector<MarkerPlacement> markers;      // empty: default_ride_markers()
    std::vector<MarkerBitmap> bitmaps;         // per marker; missing or empty: marker_pattern(id)
    Shake shake = default_shake();
    bool images = true;
    float truth_detections = 0;        // > 0: each frame's detections are the markers in front, inside the image, shortest edge at least this many pixels
    RideWorld world{};                 // drift, jumps, losses and noise; set, the ride also records one anchor that follows the known jumps
};
// The camera's distance along -z at t seconds: the travel knots, or speed times t.
[[nodiscard]] double ride_distance(const RideOptions& options, double t) noexcept;
// The route frame into the ride's AR world at t seconds: every jump up to t after the drift, the alignment a perfect localisation finds.
[[nodiscard]] Pose ride_alignment(const RideWorld& world, double t) noexcept;
// What ARCore knows of it: the known jumps up to t, the pose of the ride's recorded anchor at the route origin.
[[nodiscard]] Pose ride_known_correction(const RideWorld& world, double t) noexcept;
// The truth of a ride for metrics: its markers and per frame the alignment ({"markers": [...], "frames": [{"t", "alignment": [yaw, x, y, z]}]}).
struct RideTruth {
    std::vector<MarkerPlacement> markers;
    std::vector<std::int64_t> timestamps_ns;
    std::vector<Pose> alignment;
    [[nodiscard]] const Pose* at(std::int64_t timestamp_ns) const noexcept JAGE_LIFETIMEBOUND;  // the frame's, null for another time
};
[[nodiscard]] std::string ride_truth_json(const RideOptions& options, const Recording& ride);
Status parse_ride_truth(std::string_view json, RideTruth& out, std::string& error);
// Three stations of two A4 markers (0.15 m) to the right of the track, 15, 35 and 60 m ahead, turned 30 degrees towards it.
[[nodiscard]] std::vector<MarkerPlacement> default_ride_markers();
// A route of count markers in stations of two like the default's, the first first metres ahead and one every spacing metres after; ids from 0.
[[nodiscard]] std::vector<MarkerPlacement> route_markers(std::uint32_t count, float spacing = 20, float first = 15);
// The ride as a version 2 recording: the sensor pose at each frame's centre of exposure, the display pose a quarter turn from it, the
// painted images, exposure, skew and the motion samples of the shaken camera.
[[nodiscard]] Recording synthesize_ride(const RideOptions& options);

// Real recordings get shake added by the rotation-only homography K R K^-1 per image (blurred over the frame's exposure with blur), the shake
// composed into both poses and its rate added to the gyroscope samples; recorded detections move with their images.
struct AddShakeOptions {
    Shake shake = default_shake();
    bool blur = true;
    std::uint32_t time_samples = 0;  // 0: one per millisecond of the frame's exposure, at most 16
};
Status add_shake(Recording& recording, const AddShakeOptions& options, std::string& error);

}  // namespace jage::ar

JAGE_FP_STRICT_END
