#pragma once
// ARKit values translated to JAGE AR types (manual 40, "The ARKit backend"): pure C++, compiled on every host.
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/core/bench.hpp"
#include "jage/platform/window.hpp"

namespace jage::ar::arkit {

// SDK enum values checked against iPhoneOS ARKit/AVFoundation headers in the iOS build.
enum class ArKitTrackingState : std::int32_t { NotAvailable = 0, Limited = 1, Normal = 2 };
enum class ArKitTrackingReason : std::int32_t { None = 0, Initializing = 1, ExcessiveMotion = 2, InsufficientFeatures = 3, Relocalizing = 4 };
enum class ArKitPlaneAlignment : std::int32_t { Horizontal = 0, Vertical = 1 };
enum class ArKitPlaneClassification : std::int32_t { None = 0, Wall = 1, Floor = 2, Ceiling = 3, Table = 4, Seat = 5, Window = 6, Door = 7 };
enum class ArKitFocusMode : std::int32_t { Locked = 0, AutoFocus = 1, ContinuousAutoFocus = 2 };
enum class ArKitErrorCode : std::int32_t { UnsupportedConfiguration = 100, SensorUnavailable = 101, SensorFailed = 102, CameraUnauthorized = 103, WorldTrackingFailed = 200 };

// CGAffineTransform layout: x' = a*x + c*y + tx, y' = b*x + d*y + ty.
struct Affine2D {
    double a = 1.0, b = 0.0, c = 0.0, d = 1.0, tx = 0.0, ty = 0.0;
};

struct RawPlane {
    std::uint64_t id = 0;
    ArKitPlaneAlignment alignment = ArKitPlaneAlignment::Horizontal;
    ArKitPlaneClassification classification = ArKitPlaneClassification::None;
    std::array<float, 16> transform{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    Vec3 center{};
    float extent_width = 0.0f;
    float extent_height = 0.0f;
    float rotation_y = 0.0f;
    std::span<const Vec3> boundary_vertices;
};

struct RawHit {
    std::array<float, 16> world_transform{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    bool is_plane = false;
    std::uint64_t trackable = 0;
};

struct DisplaySelection {
    std::uint32_t rotation = 1;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Rigid pose from column-major 4x4 simd_float4x4 and its inverse round-trip.
[[nodiscard]] Pose pose_from_matrix(std::span<const float, 16> col_major) noexcept;
[[nodiscard]] std::array<float, 16> matrix_from_pose(const Pose& pose) noexcept;

// ScreenOrientation -> JAGE quarter-turn rotation (0 Portrait, 1 LandscapeRight, 2 PortraitUpsideDown, 3 LandscapeLeft).
[[nodiscard]] bool rotation_from_screen_orientation(platform::ScreenOrientation orientation, std::uint32_t& out) noexcept;
// JAGE quarter-turn rotation -> iOS 27 viewRotationAngle in degrees (0->90, 1->0, 2->270, 3->180).
[[nodiscard]] std::int32_t view_rotation_angle(std::uint32_t rotation) noexcept;
// Display-oriented camera pose: sensor pose rotated around local +Z by view_rotation_angle(rotation).
[[nodiscard]] Pose display_camera_pose(const Pose& sensor_pose, std::uint32_t rotation) noexcept;

// Selects active display (rotation, drawable size) or falls back to camera image resolution at LandscapeRight (rotation 1).
[[nodiscard]] DisplaySelection resolve_display(bool active_ok, platform::ScreenOrientation orientation, std::uint32_t drawable_w, std::uint32_t drawable_h,
                                               std::uint32_t image_w, std::uint32_t image_h) noexcept;

// Inverts ARFrame displayTransform (image->viewport) to map viewport corners (0,0),(1,0),(0,1),(1,1) into image UVs.
[[nodiscard]] bool display_transform_to_uvs(const Affine2D& display_transform, Vec2 (&uv)[4]) noexcept;

// Tracking state and reason table with interruption override.
void translate_tracking(ArKitTrackingState state, ArKitTrackingReason reason, bool interrupted, TrackingState& out_state, TrackingFailure& out_failure) noexcept;

// Thermal mapping from platform::thermal_state() (headroom is always quiet_NaN on Apple).
[[nodiscard]] Thermal thermal_from_platform(core::ThermalState state) noexcept;

// Light estimate: ambientIntensity (lm, neutral 1000) and ambientColorTemperature (K, neutral 6500) aligned with render.cpp light_scale.
[[nodiscard]] LightEstimate light_estimate_from(bool valid, double ambient_intensity_lm, double color_temperature_k) noexcept;

// CMAcceleration in G (-1 along up) -> JAGE proper acceleration in m/s^2 (+9.80665 along up).
[[nodiscard]] Vec3 accel_from_cm(double ax, double ay, double az) noexcept;

// ARPointCloud 64-bit identifier folded cleanly into FeaturePoint::id (uint32_t).
[[nodiscard]] std::uint32_t fold_point_id(std::uint64_t id64) noexcept;

// UBSan-safe NSTimeInterval seconds -> int64 nanoseconds (0 on NaN; clamped for exposure duration).
[[nodiscard]] std::int64_t saturate_seconds_to_ns(double seconds) noexcept;
[[nodiscard]] bool translate_exposure_ns(double seconds, std::int64_t& out_ns) noexcept;

// Exposure cap clamping: <= 0 returns 0 (uncapped); positive clamps into [min_ns, max_ns].
[[nodiscard]] std::int64_t clamp_exposure_ns(std::int64_t requested_ns, std::int64_t min_ns, std::int64_t max_ns) noexcept;

// Plane translation with ARPlaneExtent width/height/rotationOnYAxis, ceiling 180-deg +X flip, and local polygon vertices.
[[nodiscard]] Plane translate_plane(const RawPlane& raw);

// Hit-test result translation using hit_rotation and Euclidean distance from ray origin.
[[nodiscard]] Hit translate_hit(const RawHit& raw, Vec3 ray_origin, Vec3 ray_direction, Quat camera_rotation) noexcept;

// AVCaptureFocusMode (or fallback from FocusMode) -> CameraFocus.
[[nodiscard]] CameraFocus focus_from_av(bool has_device, ArKitFocusMode av_mode, FocusMode fallback) noexcept;

}  // namespace jage::ar::arkit
