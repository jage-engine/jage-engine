// Poses, the lens and its projection, the screen ray, the plane and point cast, names and the platform's thermal reader (manual 40).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>

#include "jage/ar/backend.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"

namespace jage::ar {
namespace {

constexpr float kPointHitTangent = 0.01f;  // a feature point within this angle (tangent) of the ray is hit

Vec3 add(Vec3 a, Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 mul(Vec3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 normalized(Vec3 v) noexcept {
    const float l = std::sqrt(dot(v, v));
    return l > 0 ? Vec3{v.x / l, v.y / l, v.z / l} : v;
}

Quat multiply(Quat a, Quat b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

std::atomic<ThermalSource> g_thermal{nullptr};

}  // namespace

// The rotation whose columns are the axes x, y and z.
Quat from_axes(Vec3 x, Vec3 y, Vec3 z) noexcept {
    const float trace = x.x + y.y + z.z;
    if (trace > 0) {
        const float s = std::sqrt(trace + 1) * 2;
        return {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    }
    if (x.x > y.y && x.x > z.z) {
        const float s = std::sqrt(1 + x.x - y.y - z.z) * 2;
        return {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    }
    if (y.y > z.z) {
        const float s = std::sqrt(1 + y.y - x.x - z.z) * 2;
        return {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    }
    const float s = std::sqrt(1 + z.z - x.x - y.y) * 2;
    return {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
}

// +y the normal, +x across the ray, +z back towards the ray's origin; looking along the normal, x is the camera's right on the surface.
Quat hit_rotation(Vec3 normal, Vec3 direction, Quat camera) noexcept {
    Vec3 x = cross(direction, normal);
    if (dot(x, x) < 1e-12f) {
        const Vec3 right = rotate(camera, {1, 0, 0});
        x = sub(right, mul(normal, dot(right, normal)));
    }
    x = normalized(x);
    return from_axes(x, normal, cross(x, normal));
}

std::string_view status_name(Status s) noexcept {
    switch (s) {
    case Status::Ok: return "ok";
    case Status::Unsupported: return "unsupported";
    case Status::NotOpen: return "not open";
    case Status::NotPaused: return "not paused";
    case Status::NotRunning: return "not running";
    case Status::NotTracking: return "not tracking";
    case Status::InvalidArgument: return "invalid argument";
    case Status::NotFound: return "not found";
    case Status::Io: return "io error";
    case Status::Corrupt: return "corrupt";
    case Status::ResourceExhausted: return "resource exhausted";
    case Status::Pending: return "pending";
    }
    return "?";
}

std::string_view backend_name(BackendKind k) noexcept {
    switch (k) {
    case BackendKind::Auto: return "auto";
    case BackendKind::Null: return "null";
    case BackendKind::ArCore: return "arcore";
    case BackendKind::ArKit: return "arkit";
    }
    return "?";
}

Vec3 rotate(Quat q, Vec3 v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = mul(cross(u, v), 2);
    return add(add(v, mul(t, q.w)), cross(u, t));
}

Pose compose(const Pose& a, const Pose& b) noexcept { return {add(a.position, rotate(a.rotation, b.position)), multiply(a.rotation, b.rotation)}; }

Pose inverse(const Pose& p) noexcept {
    const Quat r{-p.rotation.x, -p.rotation.y, -p.rotation.z, p.rotation.w};
    return {mul(rotate(r, p.position), -1), r};
}

Vec3 apply(const Pose& p, Vec3 v) noexcept { return add(p.position, rotate(p.rotation, v)); }

Mat4 projection(const Lens& lens, float near_plane, float far_plane) noexcept {
    Mat4 m;
    for (float& v : m.m) v = 0;
    m.m[0] = lens.scale_x;
    m.m[5] = lens.scale_y;
    m.m[8] = lens.offset_x;
    m.m[9] = lens.offset_y;
    m.m[10] = far_plane / (near_plane - far_plane);
    m.m[11] = -1;
    m.m[14] = near_plane * far_plane / (near_plane - far_plane);
    return m;
}

Lens lens_from_gl(std::span<const float, 16> gl) noexcept { return {gl[0], gl[5], gl[8], gl[9]}; }

float vertical_fov_degrees(const Lens& lens) noexcept {
    if (lens.scale_y <= 0) return 0;
    return static_cast<float>(2 * core::detmath::atan(1.0 / static_cast<double>(lens.scale_y)) * 180 / 3.14159265358979323846);
}

std::size_t pick_camera_config(std::span<const CameraConfig> configs, const CameraRequest& request) noexcept {
    std::size_t best = configs.size();
    std::uint64_t best_key[3] = {};
    const std::uint64_t want_area = static_cast<std::uint64_t>(request.width) * request.height;
    for (std::size_t i = 0; i < configs.size(); ++i) {
        const CameraConfig& c = configs[i];
        const std::uint64_t area = request.match == CameraMatch::Image ? static_cast<std::uint64_t>(c.image_width) * c.image_height
                                                                        : static_cast<std::uint64_t>(c.texture_width) * c.texture_height;
        const std::uint64_t key[3] = {c.facing == request.facing ? 0u : 1u,
                                      c.max_fps >= request.target_fps ? c.max_fps - request.target_fps : 1000u + request.target_fps - c.max_fps,
                                      area > want_area ? area - want_area : want_area - area};
        if (best == configs.size() || std::lexicographical_compare(key, key + 3, best_key, best_key + 3)) {
            best = i;
            std::copy(key, key + 3, best_key);
        }
    }
    return best;
}

void set_thermal_source(ThermalSource source) noexcept { g_thermal.store(source); }

Thermal platform_thermal() noexcept {
    const ThermalSource s = g_thermal.load();
    if (s != nullptr) return s();
    return {ThermalStatus::Unknown, std::numeric_limits<float>::quiet_NaN()};
}

bool screen_ray(const Frame& frame, Vec2 screen, Vec3& origin, Vec3& direction) noexcept {
    if (frame.view_width == 0 || frame.view_height == 0 || frame.lens.scale_x == 0 || frame.lens.scale_y == 0) return false;
    const float nx = 2 * screen.x / static_cast<float>(frame.view_width) - 1;
    const float ny = 1 - 2 * screen.y / static_cast<float>(frame.view_height);
    const Vec3 view{(nx + frame.lens.offset_x) / frame.lens.scale_x, (ny + frame.lens.offset_y) / frame.lens.scale_y, -1};
    origin = frame.camera.position;
    direction = rotate(frame.camera.rotation, normalized(view));
    return true;
}

bool inside_polygon(std::span<const Vec2> polygon, float x, float z) noexcept {
    bool inside = false;
    for (std::size_t i = 0, j = polygon.size() - 1; i < polygon.size(); j = i++) {
        const Vec2 a = polygon[i], b = polygon[j];
        if ((a.y > z) != (b.y > z) && x < (b.x - a.x) * (z - a.y) / (b.y - a.y) + a.x) inside = !inside;
    }
    return inside;
}

void cast_hits(const Frame& frame, std::span<const Plane> planes, std::span<const FeaturePoint> points, Vec2 screen, std::vector<Hit>& out) {
    out.clear();
    Vec3 o, d;
    if (frame.tracking != TrackingState::Tracking || !screen_ray(frame, screen, o, d)) return;
    for (const Plane& p : planes) {
        if (p.tracking != TrackingState::Tracking || p.subsumed_by != 0 || p.polygon.size() < 3) continue;
        const Vec3 n = rotate(p.center.rotation, {0, 1, 0});
        const float facing = dot(n, d);
        if (!(facing < 0)) continue;
        const float t = dot(n, sub(p.center.position, o)) / facing;
        if (!(t > 0)) continue;
        const Vec3 at = add(o, mul(d, t));
        const Vec3 local = apply(inverse(p.center), at);
        if (!inside_polygon(p.polygon, local.x, local.z)) continue;
        out.push_back({HitKind::Plane, p.id, {at, hit_rotation(n, d, frame.camera.rotation)}, t});
    }
    for (const FeaturePoint& pt : points) {
        const Vec3 v = sub(pt.position, o);
        const float t = dot(v, d);
        if (!(t > 0)) continue;
        const float off2 = dot(v, v) - t * t;
        const float limit = kPointHitTangent * t;
        if (off2 > limit * limit) continue;
        out.push_back({HitKind::Point, pt.id, {pt.position, hit_rotation({0, 1, 0}, d, frame.camera.rotation)}, std::sqrt(dot(v, v))});
    }
    std::sort(out.begin(), out.end(), [](const Hit& a, const Hit& b) {
        if (a.distance != b.distance) return a.distance < b.distance;
        if (a.kind != b.kind) return a.kind < b.kind;
        return a.trackable < b.trackable;
    });
}

std::uint64_t frame_hash(const Frame& f) noexcept {
    std::uint64_t h = 0;
    auto mix = [&h](const auto& v) { h = core::xxh64(&v, sizeof v, h); };
    mix(f.index);
    mix(f.timestamp_ns);
    mix(static_cast<std::uint8_t>(f.tracking));
    mix(static_cast<std::uint8_t>(f.failure));
    for (const float v : {f.camera.position.x, f.camera.position.y, f.camera.position.z, f.camera.rotation.x, f.camera.rotation.y, f.camera.rotation.z, f.camera.rotation.w,
                          f.lens.scale_x, f.lens.scale_y, f.lens.offset_x, f.lens.offset_y, f.intrinsics.fx, f.intrinsics.fy, f.intrinsics.cx, f.intrinsics.cy,
                          f.light.intensity, f.light.correction.x, f.light.correction.y, f.light.correction.z, f.thermal.headroom})
        mix(v);
    mix(f.intrinsics.width);
    mix(f.intrinsics.height);
    mix(static_cast<std::uint8_t>(f.light.valid));
    mix(static_cast<std::uint8_t>(f.thermal.status));
    mix(f.view_width);
    mix(f.view_height);
    // a frame without sensor data (every version 1 recording) hashes as before
    if (f.sensor.present != 0) {
        mix(f.sensor.present);
        const Pose& p = f.sensor.physical;
        for (const float v : {p.position.x, p.position.y, p.position.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w}) mix(v);
        mix(f.sensor.exposure_ns);
        mix(f.sensor.rolling_shutter_skew_ns);
    }
    return h;
}

void background_uvs(std::uint32_t rotation, std::uint32_t view_width, std::uint32_t view_height, std::uint32_t image_width, std::uint32_t image_height, Facing facing,
                    Vec2 (&uv)[4]) noexcept {
    const std::uint32_t turns = facing == Facing::Front ? (3u + rotation) & 3u : (5u - (rotation & 3u)) & 3u;
    const bool across = (turns & 1u) != 0;
    const float iw = static_cast<float>(std::max(1u, across ? image_height : image_width)), ih = static_cast<float>(std::max(1u, across ? image_width : image_height));
    const float vw = static_cast<float>(std::max(1u, view_width)), vh = static_cast<float>(std::max(1u, view_height));
    // the turned image scaled to cover the view: the share of each axis the view shows
    const float scale = std::max(vw / iw, vh / ih);
    const float fx = vw / (scale * iw), fy = vh / (scale * ih);
    const Vec2 corners[4] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    for (int i = 0; i < 4; ++i) {
        float a = 0.5f + (corners[i].x - 0.5f) * fx, b = 0.5f + (corners[i].y - 0.5f) * fy;
        if (facing == Facing::Front) a = 1.0f - a;
        for (std::uint32_t k = 0; k < turns; ++k) {
            const float u = b, v = 1.0f - a;
            a = u;
            b = v;
        }
        uv[i] = {a, b};
    }
}

bool lens_from_corners(const Intrinsics& k, const Vec2 (&uv)[4], Lens& out) noexcept {
    if (k.fx <= 0 || k.fy <= 0 || k.width == 0 || k.height == 0) return false;
    const auto d = [](float v) { return static_cast<double>(v); };
    const double w = k.width, h = k.height, fx = d(k.fx), fy = d(k.fy);
    // the sensor's ray (x right, y up, at depth 1) across the view: affine in the view's s (right) and t (down), both 0 to 1
    const double a0 = (w * d(uv[0].x) - d(k.cx)) / fx, b0 = (d(k.cy) - h * d(uv[0].y)) / fy;
    const double as = w * (d(uv[1].x) - d(uv[0].x)) / fx, at = w * (d(uv[2].x) - d(uv[0].x)) / fx;
    const double bs = -h * (d(uv[1].y) - d(uv[0].y)) / fy, bt = -h * (d(uv[2].y) - d(uv[0].y)) / fy;
    // the display's quarter turn about the optical axis that makes x follow s and y follow t
    const double turns[4][4] = {{1, 0, 0, 1}, {0, -1, 1, 0}, {-1, 0, 0, -1}, {0, 1, -1, 0}};
    for (const auto& r : turns) {
        const double xs = r[0] * as + r[1] * bs, xt = r[0] * at + r[1] * bt, ys = r[2] * as + r[3] * bs, yt = r[2] * at + r[3] * bt;
        if (xs <= 0 || yt >= 0 || std::fabs(xt) > 1e-6 * xs || std::fabs(ys) > 1e-6 * -yt) continue;
        const double x0 = r[0] * a0 + r[1] * b0, y0 = r[2] * a0 + r[3] * b0;
        const double sx = 2 / xs, sy = -2 / yt;
        out = {static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(x0 * sx + 1), static_cast<float>(y0 * sy - 1)};
        return true;
    }
    return false;
}

bool view_pixel(const Frame& f, const Lens& l, Vec3 world, Vec2& out) noexcept {
    const Vec3 c = apply(inverse(f.camera), world);
    if (c.z > -1e-3f) return false;
    const double depth = -static_cast<double>(c.z);
    const double nx = static_cast<double>(l.scale_x) * static_cast<double>(c.x) / depth - static_cast<double>(l.offset_x);
    const double ny = static_cast<double>(l.scale_y) * static_cast<double>(c.y) / depth - static_cast<double>(l.offset_y);
    out = {static_cast<float>((nx + 1) / 2 * f.view_width), static_cast<float>((1 - ny) / 2 * f.view_height)};
    return true;
}

float reprojection_error(const Frame& f, std::span<const FeaturePoint> points) noexcept {
    Lens image;
    if (!f.background.valid || f.view_width == 0 || f.view_height == 0 || !lens_from_corners(f.texture_intrinsics, f.background.uv, image)) return std::numeric_limits<float>::quiet_NaN();
    double worst = -1;
    for (const FeaturePoint& p : points) {
        Vec2 a, b;
        if (!view_pixel(f, f.lens, p.position, a) || !view_pixel(f, image, p.position, b)) continue;
        const double dx = static_cast<double>(a.x) - static_cast<double>(b.x), dy = static_cast<double>(a.y) - static_cast<double>(b.y);
        worst = std::max(worst, std::sqrt(dx * dx + dy * dy));
    }
    return worst < 0 ? std::numeric_limits<float>::quiet_NaN() : static_cast<float>(worst);
}

Intrinsics scaled_intrinsics(const Intrinsics& k, std::uint32_t width, std::uint32_t height) noexcept {
    if (k.width == width && k.height == height) return k;
    if (k.width == 0 || k.height == 0) return {0, 0, 0, 0, width, height};
    const float sx = static_cast<float>(width) / static_cast<float>(k.width), sy = static_cast<float>(height) / static_cast<float>(k.height);
    return {k.fx * sx, k.fy * sy, k.cx * sx, k.cy * sy, width, height};
}

}  // namespace jage::ar
