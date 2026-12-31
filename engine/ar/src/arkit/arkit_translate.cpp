// ARKit value translations (manual 40, "The ARKit backend"): deterministic detmath throughout (fp_policy.py clean).
#include "arkit_translate.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "jage/ar/backend.hpp"
#include "jage/ar/recording.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"

namespace jage::ar::arkit {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float kGravityMs2 = 9.80665f;

float dot3(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }

Vec3 normalize3(Vec3 v) noexcept {
    const float l = std::sqrt(dot3(v, v));
    return l > 0.0f ? Vec3{v.x / l, v.y / l, v.z / l} : v;
}

Quat quat_axis_angle(Vec3 axis, double radians) noexcept {
    const double half = 0.5 * radians;
    const float s = static_cast<float>(core::detmath::sin(half));
    const float c = static_cast<float>(core::detmath::cos(half));
    return {axis.x * s, axis.y * s, axis.z * s, c};
}

// Raw Tanner Helland blackbody RGB in [0, 1] using core::detmath.
void tanner_raw_rgb(double kelvin, double& r, double& g, double& b) noexcept {
    const double t = std::clamp(kelvin, 1000.0, 40000.0) / 100.0;
    if (t <= 66.0) {
        r = 255.0;
        g = std::clamp(99.4708025861 * core::detmath::log(t) - 161.1195681661, 0.0, 255.0);
        b = t <= 19.0 ? 0.0 : std::clamp(138.5177312231 * core::detmath::log(t - 10.0) - 305.0447927307, 0.0, 255.0);
    } else {
        r = std::clamp(329.698727446 * core::detmath::pow(t - 60.0, -0.1332047592), 0.0, 255.0);
        g = std::clamp(288.1221695283 * core::detmath::pow(t - 60.0, -0.0755148492), 0.0, 255.0);
        b = 255.0;
    }
    r /= 255.0;
    g /= 255.0;
    b /= 255.0;
}

}  // namespace

Pose pose_from_matrix(std::span<const float, 16> m) noexcept {
    const Vec3 x = normalize3({m[0], m[1], m[2]});
    const Vec3 y = normalize3({m[4], m[5], m[6]});
    const Vec3 z = normalize3({m[8], m[9], m[10]});
    return {{m[12], m[13], m[14]}, from_axes(x, y, z)};
}

std::array<float, 16> matrix_from_pose(const Pose& p) noexcept {
    const Vec3 x = rotate(p.rotation, {1.0f, 0.0f, 0.0f});
    const Vec3 y = rotate(p.rotation, {0.0f, 1.0f, 0.0f});
    const Vec3 z = rotate(p.rotation, {0.0f, 0.0f, 1.0f});
    return {x.x, x.y, x.z, 0.0f, y.x, y.y, y.z, 0.0f, z.x, z.y, z.z, 0.0f, p.position.x, p.position.y, p.position.z, 1.0f};
}

bool rotation_from_screen_orientation(platform::ScreenOrientation orientation, std::uint32_t& out) noexcept {
    switch (orientation) {
    case platform::ScreenOrientation::Portrait: out = 0; return true;
    case platform::ScreenOrientation::LandscapeRight: out = 1; return true;
    case platform::ScreenOrientation::PortraitUpsideDown: out = 2; return true;
    case platform::ScreenOrientation::LandscapeLeft: out = 3; return true;
    case platform::ScreenOrientation::Unknown: break;
    }
    return false;
}

std::int32_t view_rotation_angle(std::uint32_t rotation) noexcept {
    switch (rotation & 3u) {
    case 0: return 90;
    case 1: return 0;
    case 2: return 270;
    case 3: return 180;
    }
    return 0;
}

Pose display_camera_pose(const Pose& sensor_pose, std::uint32_t rotation) noexcept {
    const double rad = static_cast<double>(view_rotation_angle(rotation)) * (kPi / 180.0);
    return compose(sensor_pose, Pose{{0.0f, 0.0f, 0.0f}, quat_axis_angle({0.0f, 0.0f, 1.0f}, rad)});
}

DisplaySelection resolve_display(bool active_ok, platform::ScreenOrientation orientation, std::uint32_t drawable_w, std::uint32_t drawable_h,
                                 std::uint32_t image_w, std::uint32_t image_h) noexcept {
    std::uint32_t rot = 1;
    if (active_ok && drawable_w > 0 && drawable_h > 0 && rotation_from_screen_orientation(orientation, rot)) {
        return {rot, drawable_w, drawable_h};
    }
    return {1u, image_w, image_h};
}

bool display_transform_to_uvs(const Affine2D& t, Vec2 (&uv)[4]) noexcept {
    const double det = t.a * t.d - t.b * t.c;
    if (!std::isfinite(det) || std::fabs(det) < 1e-12) return false;
    const double ia = t.d / det;
    const double ib = -t.b / det;
    const double ic = -t.c / det;
    const double id = t.a / det;
    const double itx = (t.c * t.ty - t.d * t.tx) / det;
    const double ity = (t.b * t.tx - t.a * t.ty) / det;
    constexpr double corners[4][2] = {{0.0, 0.0}, {1.0, 0.0}, {0.0, 1.0}, {1.0, 1.0}};
    for (int i = 0; i < 4; ++i) {
        const double sx = corners[i][0], sy = corners[i][1];
        uv[i] = {static_cast<float>(ia * sx + ic * sy + itx), static_cast<float>(ib * sx + id * sy + ity)};
    }
    return true;
}

void translate_tracking(ArKitTrackingState state, ArKitTrackingReason reason, bool interrupted, TrackingState& out_state, TrackingFailure& out_failure) noexcept {
    if (interrupted) {
        out_state = TrackingState::Paused;
        out_failure = TrackingFailure::CameraUnavailable;
        return;
    }
    switch (state) {
    case ArKitTrackingState::Normal:
        out_state = TrackingState::Tracking;
        out_failure = TrackingFailure::None;
        return;
    case ArKitTrackingState::NotAvailable:
        out_state = TrackingState::Stopped;
        out_failure = TrackingFailure::BadState;
        return;
    case ArKitTrackingState::Limited:
        out_state = TrackingState::Paused;
        switch (reason) {
        case ArKitTrackingReason::ExcessiveMotion: out_failure = TrackingFailure::ExcessiveMotion; return;
        case ArKitTrackingReason::InsufficientFeatures: out_failure = TrackingFailure::InsufficientFeatures; return;
        case ArKitTrackingReason::Relocalizing: out_failure = TrackingFailure::BadState; return;
        case ArKitTrackingReason::Initializing:
        case ArKitTrackingReason::None: out_failure = TrackingFailure::None; return;
        }
        out_failure = TrackingFailure::None;
        return;
    }
    out_state = TrackingState::Stopped;
    out_failure = TrackingFailure::BadState;
}

Thermal thermal_from_platform(core::ThermalState state) noexcept {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    switch (state) {
    case core::ThermalState::Nominal: return {ThermalStatus::None, nan};
    case core::ThermalState::Light: return {ThermalStatus::Light, nan};
    case core::ThermalState::Moderate: return {ThermalStatus::Moderate, nan};
    case core::ThermalState::Severe: return {ThermalStatus::Severe, nan};
    case core::ThermalState::Critical: return {ThermalStatus::Critical, nan};
    case core::ThermalState::Unknown: break;
    }
    return {ThermalStatus::Unknown, nan};
}

LightEstimate light_estimate_from(bool valid, double ambient_intensity_lm, double color_temperature_k) noexcept {
    LightEstimate out;
    if (!valid || !std::isfinite(ambient_intensity_lm) || !std::isfinite(color_temperature_k)) return out;
    out.valid = true;
    // Match render.cpp light_scale = pow(intensity, 2.2) / 0.18 so 1000 lm evaluates 1.0 and lumen ratios stay linear.
    const double linear = std::max(0.0, ambient_intensity_lm / 1000.0) * 0.18;
    const double gamma_intensity = linear > 0.0 ? core::detmath::pow(linear, 1.0 / 2.2) : 0.0;
    out.intensity = static_cast<float>(std::clamp(gamma_intensity, 0.0, 1.0));
    double r = 1.0, g = 1.0, b = 1.0;
    double r65 = 1.0, g65 = 1.0, b65 = 1.0;
    tanner_raw_rgb(color_temperature_k, r, g, b);
    tanner_raw_rgb(6500.0, r65, g65, b65);
    const double rr = r65 > 0.0 ? r / r65 : 1.0;
    const double gg = g65 > 0.0 ? g / g65 : 1.0;
    const double bb = b65 > 0.0 ? b / b65 : 1.0;
    const double norm = gg > 1e-6 ? gg : 1.0;
    out.correction = {static_cast<float>(rr / norm), 1.0f, static_cast<float>(bb / norm)};
    return out;
}

Vec3 accel_from_cm(double ax, double ay, double az) noexcept {
    return {-static_cast<float>(ax) * kGravityMs2, -static_cast<float>(ay) * kGravityMs2, -static_cast<float>(az) * kGravityMs2};
}

std::uint32_t fold_point_id(std::uint64_t id64) noexcept { return static_cast<std::uint32_t>(id64 ^ (id64 >> 32)); }

std::int64_t saturate_seconds_to_ns(double seconds) noexcept {
    if (!std::isfinite(seconds)) return 0;
    return core::saturate_cast<std::int64_t>(std::round(seconds * 1e9));
}

bool translate_exposure_ns(double seconds, std::int64_t& out_ns) noexcept {
    if (!std::isfinite(seconds) || seconds < 0.0) {
        out_ns = 0;
        return false;
    }
    out_ns = std::clamp<std::int64_t>(saturate_seconds_to_ns(seconds), 0, kMaxTimestampNs);
    return true;
}

std::int64_t clamp_exposure_ns(std::int64_t requested_ns, std::int64_t min_ns, std::int64_t max_ns) noexcept {
    if (requested_ns <= 0) return 0;
    if (max_ns > 0 && min_ns <= max_ns) return std::clamp(requested_ns, min_ns, max_ns);
    return requested_ns;
}

Plane translate_plane(const RawPlane& raw) {
    Plane p;
    p.id = raw.id;
    p.tracking = TrackingState::Tracking;
    if (raw.alignment == ArKitPlaneAlignment::Vertical) {
        p.type = PlaneType::Vertical;
    } else {
        p.type = raw.classification == ArKitPlaneClassification::Ceiling ? PlaneType::HorizontalDown : PlaneType::HorizontalUp;
    }
    const Pose anchor_pose = pose_from_matrix(raw.transform);
    Pose center_pose = compose(anchor_pose, Pose{raw.center, quat_axis_angle({0.0f, 1.0f, 0.0f}, static_cast<double>(raw.rotation_y))});
    if (p.type == PlaneType::HorizontalDown) {
        center_pose = compose(center_pose, Pose{{0.0f, 0.0f, 0.0f}, quat_axis_angle({1.0f, 0.0f, 0.0f}, kPi)});
    }
    p.center = center_pose;
    p.extent_x = raw.extent_width;
    p.extent_z = raw.extent_height;
    const Pose inv_center = inverse(center_pose);
    p.polygon.reserve(raw.boundary_vertices.size());
    for (const Vec3& local_v : raw.boundary_vertices) {
        const Vec3 world_v = apply(anchor_pose, local_v);
        const Vec3 plane_v = apply(inv_center, world_v);
        p.polygon.push_back({plane_v.x, plane_v.z});
    }
    return p;
}

Hit translate_hit(const RawHit& raw, Vec3 ray_origin, Vec3 ray_direction, Quat camera_rotation) noexcept {
    Hit h;
    h.kind = raw.is_plane ? HitKind::Plane : HitKind::Point;
    h.trackable = raw.is_plane ? raw.trackable : 0;
    const Vec3 pos{raw.world_transform[12], raw.world_transform[13], raw.world_transform[14]};
    const Vec3 delta{pos.x - ray_origin.x, pos.y - ray_origin.y, pos.z - ray_origin.z};
    h.distance = std::sqrt(dot3(delta, delta));
    Vec3 normal = normalize3({raw.world_transform[4], raw.world_transform[5], raw.world_transform[6]});
    if (dot3(normal, normal) < 1e-6f) normal = {0.0f, 1.0f, 0.0f};
    if (dot3(normal, ray_direction) > 0.0f) normal = {-normal.x, -normal.y, -normal.z};
    h.pose = {pos, hit_rotation(normal, ray_direction, camera_rotation)};
    return h;
}

CameraFocus focus_from_av(bool has_device, ArKitFocusMode av_mode, FocusMode fallback) noexcept {
    CameraFocus out;
    out.valid = true;
    out.diopters = 0.0f;
    if (has_device) {
        switch (av_mode) {
        case ArKitFocusMode::Locked: out.autofocus = 0; return out;
        case ArKitFocusMode::AutoFocus: out.autofocus = 1; return out;
        case ArKitFocusMode::ContinuousAutoFocus: out.autofocus = 3; return out;
        }
    }
    out.autofocus = fallback == FocusMode::Auto ? std::uint8_t{3} : std::uint8_t{0};
    return out;
}

}  // namespace jage::ar::arkit
