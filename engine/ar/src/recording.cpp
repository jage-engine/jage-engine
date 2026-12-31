// JAGE's AR recording: the little-endian writer, the bounded record reader, the streaming writer thread and the synthetic orbit (manual 40, "Recording format").
#include "jage/ar/recording.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>

#include "jage/ar/backend.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::ar {
namespace {

constexpr char kMagic[6] = {'J', 'A', 'G', 'E', 'A', 'R'};
constexpr std::size_t kRecordHeader = 8, kFooterBytes = 56;
constexpr std::size_t kFlushBytes = std::size_t{1} << 20;  // the writer's output buffer before one system call
constexpr std::size_t kDirectBytes = std::size_t{64} << 10;  // a payload this large is written as it is, not copied into the buffer
constexpr std::size_t kPoolBuffers = 8;
constexpr std::size_t kWakeBytes = std::size_t{1} << 20;

struct Writer {
    std::vector<std::uint8_t>& out;
    void u8(std::uint8_t v) { out.push_back(v); }
    void u16(std::uint16_t v) { for (int i = 0; i < 2; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
    void u32(std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
    void u64(std::uint64_t v) { for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
    void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }
    void f32(float v) { u32(std::bit_cast<std::uint32_t>(v)); }
    void pose(const Pose& p) { for (const float v : {p.position.x, p.position.y, p.position.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w}) f32(v); }
};

struct Reader {
    std::span<const std::uint8_t> in;
    std::size_t at = 0;
    std::string error;
    std::size_t base = 0;  // the span's offset in the file, for the reasons
    bool need(std::size_t n, std::string_view what) {
        if (!error.empty()) return false;
        if (in.size() - at < n) { error = "truncated at byte " + std::to_string(base + at) + " reading " + std::string(what); return false; }
        return true;
    }
    std::uint64_t le(std::size_t n, std::string_view what) {
        if (!need(n, what)) return 0;
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(in[at + i]) << (8 * i);
        at += n;
        return v;
    }
    std::uint8_t u8(std::string_view what) { return static_cast<std::uint8_t>(le(1, what)); }
    std::uint16_t u16(std::string_view what) { return static_cast<std::uint16_t>(le(2, what)); }
    std::uint32_t u32(std::string_view what) { return static_cast<std::uint32_t>(le(4, what)); }
    std::uint64_t u64(std::string_view what) { return le(8, what); }
    std::int64_t i64(std::string_view what) { return static_cast<std::int64_t>(le(8, what)); }
    float f32(std::string_view what) { return std::bit_cast<float>(u32(what)); }
    float finite(std::string_view what) {
        const float v = f32(what);
        if (error.empty() && !std::isfinite(v)) error = "a non-finite " + std::string(what) + " at byte " + std::to_string(base + at - 4);
        return v;
    }
    Pose pose(std::string_view what) {
        Pose p;
        p.position = {finite(what), finite(what), finite(what)};
        p.rotation = {finite(what), finite(what), finite(what), finite(what)};
        return p;
    }
    bool bounded(std::uint32_t value, std::uint32_t limit, std::string_view what) {
        if (!error.empty()) return false;
        if (value > limit) { error = std::string(what) + " " + std::to_string(value) + " over the limit " + std::to_string(limit); return false; }
        return true;
    }
    template <typename E> E enumeration(std::uint8_t max, std::string_view what) {
        const std::uint8_t v = u8(what);
        if (error.empty() && v > max) error = std::string(what) + " " + std::to_string(v) + " out of range";
        return static_cast<E>(v);
    }
    void zero(std::uint64_t v, std::string_view what) {
        if (error.empty() && v != 0) error = "non-zero " + std::string(what);
    }
};

bool same_bits(const Pose& a, const Pose& b) {
    const float x[7] = {a.position.x, a.position.y, a.position.z, a.rotation.x, a.rotation.y, a.rotation.z, a.rotation.w};
    const float y[7] = {b.position.x, b.position.y, b.position.z, b.rotation.x, b.rotation.y, b.rotation.z, b.rotation.w};
    for (int i = 0; i < 7; ++i)
        if (std::bit_cast<std::uint32_t>(x[i]) != std::bit_cast<std::uint32_t>(y[i])) return false;
    return true;
}

void write_hit(Writer& w, const Hit& h) {
    w.u8(static_cast<std::uint8_t>(h.kind));
    w.u8(0);
    w.u16(0);
    w.u64(h.trackable);
    w.pose(h.pose);
    w.f32(h.distance);
}

Hit read_hit(Reader& r) {
    Hit h;
    h.kind = r.enumeration<HitKind>(1, "hit kind");
    const std::uint8_t pad8 = r.u8("hit padding");
    const std::uint16_t pad16 = r.u16("hit padding");
    if ((pad8 != 0 || pad16 != 0) && r.error.empty()) r.error = "non-zero hit padding";
    h.trackable = r.u64("hit trackable");
    h.pose = r.pose("hit pose");
    h.distance = r.finite("hit distance");
    return h;
}

// The fields both versions store per frame, from the timestamp to the thermal headroom.
void write_frame_fields(Writer& w, const Frame& f) {
    w.u64(static_cast<std::uint64_t>(f.timestamp_ns));
    w.u8(static_cast<std::uint8_t>(f.tracking));
    w.u8(static_cast<std::uint8_t>(f.failure));
    w.u8(f.light.valid ? 1 : 0);
    w.u8(static_cast<std::uint8_t>(f.thermal.status));
    w.pose(f.camera);
    for (const float v : {f.lens.scale_x, f.lens.scale_y, f.lens.offset_x, f.lens.offset_y, f.intrinsics.fx, f.intrinsics.fy, f.intrinsics.cx, f.intrinsics.cy}) w.f32(v);
    w.u32(f.intrinsics.width);
    w.u32(f.intrinsics.height);
    for (const float v : {f.light.intensity, f.light.correction.x, f.light.correction.y, f.light.correction.z, f.thermal.headroom}) w.f32(v);
}

constexpr std::size_t kSensorBytes = 48;
// Where a frame payload's sensor block starts: the index, then the fields of version 1.
std::size_t sensor_offset() {
    static const std::size_t offset = [] {
        std::vector<std::uint8_t> b;
        Writer w{b};
        write_frame_fields(w, Frame{});
        return 8 + b.size();
    }();
    return offset;
}

void read_frame_fields(Reader& r, Frame& f) {
    f.timestamp_ns = static_cast<std::int64_t>(r.u64("timestamp"));
    f.tracking = r.enumeration<TrackingState>(2, "tracking state");
    f.failure = r.enumeration<TrackingFailure>(5, "tracking failure");
    f.light.valid = r.enumeration<std::uint8_t>(1, "light valid") != 0;
    f.thermal.status = r.enumeration<ThermalStatus>(7, "thermal status");
    f.camera = r.pose("camera pose");
    f.lens = {r.finite("lens"), r.finite("lens"), r.finite("lens"), r.finite("lens")};
    f.intrinsics.fx = r.finite("intrinsics");
    f.intrinsics.fy = r.finite("intrinsics");
    f.intrinsics.cx = r.finite("intrinsics");
    f.intrinsics.cy = r.finite("intrinsics");
    f.intrinsics.width = r.u32("intrinsics width");
    f.intrinsics.height = r.u32("intrinsics height");
    f.light.intensity = r.finite("light intensity");
    f.light.correction = {r.finite("colour correction"), r.finite("colour correction"), r.finite("colour correction")};
    f.thermal.headroom = r.f32("thermal headroom");
}

void write_planes_points(Writer& w, std::span<const Plane> planes, std::span<const FeaturePoint> points) {
    w.u32(static_cast<std::uint32_t>(planes.size()));
    for (const Plane& p : planes) {
        w.u64(p.id);
        w.u64(p.subsumed_by);
        w.u8(static_cast<std::uint8_t>(p.type));
        w.u8(static_cast<std::uint8_t>(p.tracking));
        w.u16(0);
        w.u32(static_cast<std::uint32_t>(p.polygon.size()));
        w.pose(p.center);
        w.f32(p.extent_x);
        w.f32(p.extent_z);
        for (const Vec2 v : p.polygon) { w.f32(v.x); w.f32(v.y); }
    }
    w.u32(static_cast<std::uint32_t>(points.size()));
    for (const FeaturePoint& p : points) {
        w.u32(p.id);
        for (const float v : {p.position.x, p.position.y, p.position.z, p.confidence}) w.f32(v);
    }
}

bool read_image(Reader& r, RecordedFrame& rf) {
    rf.image_width = r.u32("image width");
    rf.image_height = r.u32("image height");
    if (!r.bounded(rf.image_width, kMaxImageSide, "image width") || !r.bounded(rf.image_height, kMaxImageSide, "image height")) return false;
    const std::size_t bytes = static_cast<std::size_t>(rf.image_width) * rf.image_height;
    if (!r.need(bytes, "image")) return false;
    rf.luminance.assign(r.in.begin() + static_cast<std::ptrdiff_t>(r.at), r.in.begin() + static_cast<std::ptrdiff_t>(r.at + bytes));
    r.at += bytes;
    return true;
}

bool read_planes_points(Reader& r, RecordedFrame& rf) {
    const std::uint32_t planes = r.u32("plane count");
    if (!r.bounded(planes, kMaxPlanes, "plane count")) return false;
    rf.planes.resize(planes);
    for (Plane& p : rf.planes) {
        p.id = r.u64("plane id");
        p.subsumed_by = r.u64("plane subsumed by");
        p.type = r.enumeration<PlaneType>(2, "plane type");
        p.tracking = r.enumeration<TrackingState>(2, "plane tracking");
        if (r.u16("plane padding") != 0 && r.error.empty()) r.error = "non-zero plane padding";
        const std::uint32_t vertices = r.u32("polygon size");
        if (!r.bounded(vertices, kMaxPolygon, "polygon size")) return false;
        p.center = r.pose("plane pose");
        p.extent_x = r.finite("plane extent");
        p.extent_z = r.finite("plane extent");
        if (!r.need(static_cast<std::size_t>(vertices) * 8, "polygon")) return false;
        p.polygon.resize(vertices);
        for (Vec2& v : p.polygon) v = {r.finite("polygon"), r.finite("polygon")};
    }
    const std::uint32_t points = r.u32("point count");
    if (!r.bounded(points, kMaxPoints, "point count") || !r.need(static_cast<std::size_t>(points) * 20, "points")) return false;
    rf.points.resize(points);
    for (FeaturePoint& p : rf.points) {
        p.id = r.u32("point id");
        p.position = {r.finite("point"), r.finite("point"), r.finite("point")};
        p.confidence = r.finite("point confidence");
    }
    return r.error.empty();
}

void write_taps(Writer& w, std::span<const Tap> taps) {
    for (const Tap& t : taps) {
        w.f32(t.screen.x);
        w.f32(t.screen.y);
        w.u32(static_cast<std::uint32_t>(t.hits.size()));
        for (const Hit& h : t.hits) write_hit(w, h);
    }
}

bool read_taps(Reader& r, std::vector<Tap>& taps, std::uint32_t limit) {
    const std::uint32_t count = r.u32("tap count");
    if (!r.bounded(count, limit, "tap count")) return false;
    taps.resize(count);
    for (Tap& t : taps) {
        t.screen = {r.finite("tap"), r.finite("tap")};
        const std::uint32_t hits = r.u32("hit count");
        if (!r.bounded(hits, kMaxHits, "hit count")) return false;
        t.hits.resize(hits);
        for (Hit& h : t.hits) h = read_hit(r);
    }
    return r.error.empty();
}

void write_frame_v1(Writer& w, const RecordedFrame& rf) {
    write_frame_fields(w, rf.frame);
    w.u32(rf.image_width);
    w.u32(rf.image_height);
    w.out.insert(w.out.end(), rf.luminance.begin(), rf.luminance.end());
    write_planes_points(w, rf.planes, rf.points);
    w.u32(static_cast<std::uint32_t>(rf.taps.size()));
    write_taps(w, rf.taps);
}

bool read_frame_v1(Reader& r, RecordedFrame& rf, std::vector<Tap>& taps) {
    read_frame_fields(r, rf.frame);
    if (!read_image(r, rf) || !read_planes_points(r, rf)) return false;
    return read_taps(r, taps, kMaxTaps);
}

void write_detection(Writer& w, const Detection& d) {
    w.i64(d.frame_timestamp_ns);
    w.u32(d.id);
    w.u8(d.hamming);
    w.u8(0);
    w.u16(0);
    w.f32(d.margin);
    for (const Vec2 c : d.corners) { w.f32(c.x); w.f32(c.y); }
}

void write_imu(Writer& w, const ImuSample& s) {
    w.u8(static_cast<std::uint8_t>(s.kind));
    w.u8(0);
    w.u16(0);
    w.i64(s.timestamp_ns);
    w.f32(s.value.x);
    w.f32(s.value.y);
    w.f32(s.value.z);
}

void begin_record(Writer& w, RecordKind kind, std::size_t length) {
    w.u8(static_cast<std::uint8_t>(kind));
    w.u8(0);
    w.u16(0);
    w.u32(static_cast<std::uint32_t>(length));
}

void write_header(Writer& w, const RecordingHeader& h) {
    for (const char c : kMagic) w.u8(static_cast<std::uint8_t>(c));
    w.u16(static_cast<std::uint16_t>(h.version));
    if (h.version == 1) w.u32(h.frames);
    for (const std::uint32_t v : {h.camera.image_width, h.camera.image_height, h.camera.texture_width, h.camera.texture_height, h.camera.min_fps, h.camera.max_fps,
                                  static_cast<std::uint32_t>(h.camera.facing), h.view_width, h.view_height, h.display_rotation})
        w.u32(v);
    if (h.version == 1) return;
    w.u8(static_cast<std::uint8_t>(h.images));
    w.u8(0);
    w.u16(0);
    w.u32(h.every);
}

void write_footer(Writer& w, const RecordingFooter& f) {
    begin_record(w, RecordKind::Footer, kFooterBytes);
    for (const std::uint64_t v : {f.frames, f.frames_dropped, f.imu, f.imu_dropped, f.detections, f.detections_dropped, f.taps_dropped}) w.u64(v);
}

std::string_view kind_name(std::uint8_t kind) {
    switch (kind) {
    case 2: return "taps";
    case 3: return "detections";
    case 4: return "imu";
    default: return "record";
    }
}

Pose look_at(Vec3 eye, Vec3 target) {
    const Vec3 f{target.x - eye.x, target.y - eye.y, target.z - eye.z};
    const float fl = std::sqrt(f.x * f.x + f.y * f.y + f.z * f.z);
    const Vec3 fwd{f.x / fl, f.y / fl, f.z / fl};
    Vec3 right{-fwd.z, 0, fwd.x};
    const float rl = std::sqrt(right.x * right.x + right.z * right.z);
    right = {right.x / rl, 0, right.z / rl};
    const Vec3 back{-fwd.x, -fwd.y, -fwd.z};
    const Vec3 up{back.y * right.z - back.z * right.y, back.z * right.x - back.x * right.z, back.x * right.y - back.y * right.x};
    const float trace = right.x + up.y + back.z;
    Quat q;
    if (trace > 0) {
        const float s = std::sqrt(trace + 1) * 2;
        q = {(up.z - back.y) / s, (back.x - right.z) / s, (right.y - up.x) / s, 0.25f * s};
    } else if (right.x > up.y && right.x > back.z) {
        const float s = std::sqrt(1 + right.x - up.y - back.z) * 2;
        q = {0.25f * s, (up.x + right.y) / s, (back.x + right.z) / s, (up.z - back.y) / s};
    } else if (up.y > back.z) {
        const float s = std::sqrt(1 + up.y - right.x - back.z) * 2;
        q = {(up.x + right.y) / s, 0.25f * s, (back.y + up.z) / s, (back.x - right.z) / s};
    } else {
        const float s = std::sqrt(1 + back.z - right.x - up.y) * 2;
        q = {(back.x + right.z) / s, (back.y + up.z) / s, 0.25f * s, (right.y - up.x) / s};
    }
    return {eye, q};
}

std::vector<Vec2> octagon(float radius) {
    std::vector<Vec2> out;
    for (int i = 0; i < 8; ++i) {
        const double a = static_cast<double>(i) * 3.14159265358979323846 / 4;
        out.push_back({static_cast<float>(static_cast<double>(radius) * core::detmath::cos(a)), static_cast<float>(static_cast<double>(radius) * core::detmath::sin(a))});
    }
    return out;
}

// The version 2 orbit's camera in double precision: the orbit's look-at turned by a small rotational shake about the camera's x and y.
struct Qd {
    double x = 0, y = 0, z = 0, w = 1;
};
Qd mul(const Qd& a, const Qd& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Qd axis_angle(double x, double y, double z, double angle) {
    const double s = core::detmath::sin(angle / 2);
    return {x * s, y * s, z * s, core::detmath::cos(angle / 2)};
}
constexpr double kPi = 3.14159265358979323846;
constexpr double kGravity = 9.80665;

Qd look_at_d(double ex, double ey, double ez, double tx, double ty, double tz) {
    const double fx = tx - ex, fy = ty - ey, fz = tz - ez;
    const double fl = std::sqrt(fx * fx + fy * fy + fz * fz);
    const double dx = fx / fl, dy = fy / fl, dz = fz / fl;
    double rx = -dz, rz = dx;
    const double rl = std::sqrt(rx * rx + rz * rz);
    rx /= rl;
    rz /= rl;
    const double bx = -dx, by = -dy, bz = -dz;
    const double ux = by * rz, uy = bz * rx - bx * rz, uz = -by * rx;
    const double trace = rx + uy + bz;
    if (trace > 0) {
        const double s = std::sqrt(trace + 1) * 2;
        return {(uz - by) / s, (bx - rz) / s, (0 - ux) / s, 0.25 * s};
    }
    if (rx > uy && rx > bz) {
        const double s = std::sqrt(1 + rx - uy - bz) * 2;
        return {0.25 * s, (ux + 0) / s, (bx + rz) / s, (uz - by) / s};
    }
    if (uy > bz) {
        const double s = std::sqrt(1 + uy - rx - bz) * 2;
        return {(ux + 0) / s, 0.25 * s, (by + uz) / s, (bx - rz) / s};
    }
    const double s = std::sqrt(1 + bz - rx - uy) * 2;
    return {(bx + rz) / s, (by + uz) / s, 0.25 * s, (0 - ux) / s};
}

struct Orbit {
    double t0 = 1.0, fps = 30, frames = 24;
    double angle(double t) const { return (t - t0) * fps * kPi / (2 * frames); }
    double eye_x(double t) const { return 2 * core::detmath::cos(angle(t)); }
    double eye_z(double t) const { return 2 * core::detmath::sin(angle(t)); }
    // the display-oriented camera at time t (seconds on the frames' clock)
    Qd camera(double t) const {
        const double s = t - t0;
        const double pitch = 0.02 * core::detmath::sin(2 * kPi * 3.1 * s) + 0.008 * core::detmath::sin(2 * kPi * 11.3 * s + 0.4);
        const double yaw = 0.015 * core::detmath::sin(2 * kPi * 6.7 * s + 1.1) + 0.004 * core::detmath::sin(2 * kPi * 31.0 * s);
        return mul(mul(look_at_d(eye_x(t), 1.4, eye_z(t), 0, 0.3, 0), axis_angle(1, 0, 0, pitch)), axis_angle(0, 1, 0, yaw));
    }
    // the sensor's: a back camera mounted a quarter turn from the portrait display
    Qd physical(double t) const { return mul(camera(t), axis_angle(0, 0, 1, -kPi / 2)); }
};

// Body rates of the physical camera by a central difference of its orientation; specific force is gravity turned into the body.
void orbit_imu(const Orbit& o, double t, Vec3& gyro, Vec3& accel) {
    constexpr double h = 1e-4;
    const Qd q = o.physical(t), a = o.physical(t - h), b = o.physical(t + h);
    const Qd c{-q.x, -q.y, -q.z, q.w};
    const Qd d = mul(c, Qd{(b.x - a.x) / (2 * h), (b.y - a.y) / (2 * h), (b.z - a.z) / (2 * h), (b.w - a.w) / (2 * h)});
    gyro = {static_cast<float>(2 * d.x), static_cast<float>(2 * d.y), static_cast<float>(2 * d.z)};
    // R^T * (0, g, 0) for the unit quaternion q
    const double gx = 2 * (q.x * q.y + q.w * q.z) * kGravity, gy = (1 - 2 * (q.x * q.x + q.z * q.z)) * kGravity, gz = 2 * (q.y * q.z - q.w * q.x) * kGravity;
    accel = {static_cast<float>(gx), static_cast<float>(gy), static_cast<float>(gz)};
}

Quat to_quat(const Qd& q) { return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w)}; }

}  // namespace

bool halve_luminance(const ImageView& image, std::span<std::uint8_t> out) noexcept {
    const std::size_t w = image.width, h = image.height, stride = image.row_stride, hw = w / 2, hh = h / 2;
    if (stride < w || out.size() < hw * hh || (h > 0 && image.luminance.size() < (h - 1) * stride + w)) return false;
    const std::uint8_t* src = image.luminance.data();
    for (std::size_t y = 0; y < hh; ++y) {
        const std::uint8_t* a = src + 2 * y * stride;
        const std::uint8_t* b = a + stride;
        std::uint8_t* o = out.data() + y * hw;
        for (std::size_t x = 0; x < hw; ++x) o[x] = static_cast<std::uint8_t>((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
    }
    return true;
}

void encode_frame_payload(const FramePayload& p, std::vector<std::uint8_t>& out) {
    out.clear();
    Writer w{out};
    const Frame& f = *p.frame;
    w.u64(f.index);
    write_frame_fields(w, f);
    w.u8(f.sensor.present);
    w.u8(0);
    w.u16(0);
    w.pose(f.sensor.physical);
    w.i64(f.sensor.exposure_ns);
    w.i64(f.sensor.rolling_shutter_skew_ns);
    const std::size_t size_at = out.size();
    w.u32(0);
    w.u32(0);
    if (p.image != nullptr) {
        const ImageView& v = *p.image;
        const std::uint32_t iw = p.half ? v.width / 2 : v.width, ih = p.half ? v.height / 2 : v.height;
        const std::size_t bytes = static_cast<std::size_t>(iw) * ih;
        out.resize(size_at + 8 + bytes);
        const std::span<std::uint8_t> dst(out.data() + size_at + 8, bytes);
        if (iw > 0 && ih > 0 && iw <= kMaxImageSide && ih <= kMaxImageSide && (p.half ? halve_luminance(v, dst) : pack_luminance(v, dst))) {
            for (int i = 0; i < 4; ++i) {
                out[size_at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(iw >> (8 * i));
                out[size_at + 4 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(ih >> (8 * i));
            }
        } else {
            out.resize(size_at + 8);
        }
    }
    write_planes_points(w, p.planes, p.points);
    w.u32(static_cast<std::uint32_t>(p.anchors.size()));
    for (const AnchorInfo& a : p.anchors) {
        w.u64(a.id);
        w.u64(a.trackable);
        w.u8(static_cast<std::uint8_t>(a.tracking));
        w.u8(0);
        w.u16(0);
        w.pose(a.pose);
    }
}

std::vector<std::uint8_t> encode_recording(const Recording& r) {
    std::vector<std::uint8_t> out;
    Writer w{out};
    RecordingHeader h;
    h.version = r.version == 1 ? 1 : kRecordingVersion;
    h.camera = r.camera;
    h.view_width = r.view_width;
    h.view_height = r.view_height;
    h.display_rotation = r.display_rotation;
    h.images = r.images;
    h.every = r.every;
    h.frames = static_cast<std::uint32_t>(r.frames.size());
    write_header(w, h);
    if (h.version == 1) {
        for (const RecordedFrame& f : r.frames) write_frame_v1(w, f);
        return out;
    }
    RecordingFooter footer = r.footer;
    footer.frames = r.frames.size();
    footer.imu = footer.detections = 0;
    std::vector<std::uint8_t> payload;
    for (const RecordedFrame& rf : r.frames) {
        const ImageView image{rf.image_width, rf.image_height, rf.frame.timestamp_ns, rf.luminance, {}, rf.image_width};
        encode_frame_payload({&rf.frame, rf.luminance.empty() ? nullptr : &image, false, rf.planes, rf.points, rf.anchors}, payload);
        begin_record(w, RecordKind::Frame, payload.size());
        out.insert(out.end(), payload.begin(), payload.end());
        if (!rf.taps.empty()) {
            payload.clear();
            Writer t{payload};
            t.u32(static_cast<std::uint32_t>(rf.taps.size()));
            write_taps(t, rf.taps);
            begin_record(w, RecordKind::Taps, payload.size());
            out.insert(out.end(), payload.begin(), payload.end());
        }
        if (!rf.detections.empty()) {
            begin_record(w, RecordKind::Detections, 4 + rf.detections.size() * 52);
            w.u32(static_cast<std::uint32_t>(rf.detections.size()));
            for (const Detection& d : rf.detections) write_detection(w, d);
            footer.detections += rf.detections.size();
        }
        if (!rf.imu.empty()) {
            begin_record(w, RecordKind::Imu, 4 + rf.imu.size() * 24);
            w.u32(static_cast<std::uint32_t>(rf.imu.size()));
            for (const ImuSample& s : rf.imu) write_imu(w, s);
            footer.imu += rf.imu.size();
        }
    }
    write_footer(w, footer);
    return out;
}

// ---- the record reader

Status RecordingReader::fail(std::string& error, std::string why) {
    failed_ = true;
    error = std::move(why);
    return Status::Corrupt;
}

Status RecordingReader::open(std::string_view path, std::string& error) {
    if (!map_.open(path)) {
        error = "cannot read " + std::string(path);
        return Status::Io;
    }
    bytes_ = map_.bytes();
    return start(error);
}

Status RecordingReader::open(std::span<const std::uint8_t> bytes, std::string& error) {
    map_.close();
    bytes_ = bytes;
    return start(error);
}

Status RecordingReader::start(std::string& error) {
    at_ = 0;
    header_ = {};
    frame_ = {};
    footer_ = seen_ = {};
    frames_read_ = 0;
    last_gap_ = 0;
    pending_taps_ = done_ = failed_ = any_frame_ = false;
    last_imu_[0] = last_imu_[1] = INT64_MIN;
    Reader r{bytes_, 0, {}, 0};
    if (!r.need(8, "header") || std::memcmp(bytes_.data(), kMagic, sizeof kMagic) != 0) return fail(error, "not an AR recording (no JAGEAR magic)");
    r.at = 6;
    header_.version = r.u16("version");
    if (header_.version != 1 && header_.version != 2) return fail(error, "recording version " + std::to_string(header_.version) + ", this build reads 1 and 2");
    if (header_.version == 1) header_.frames = r.u32("frame count");
    header_.camera.image_width = r.u32("camera");
    header_.camera.image_height = r.u32("camera");
    header_.camera.texture_width = r.u32("camera");
    header_.camera.texture_height = r.u32("camera");
    header_.camera.min_fps = r.u32("camera");
    header_.camera.max_fps = r.u32("camera");
    const std::uint32_t facing = r.u32("facing");
    header_.camera.facing = facing == 1 ? Facing::Front : Facing::Back;
    header_.view_width = r.u32("view");
    header_.view_height = r.u32("view");
    header_.display_rotation = r.u32("display rotation");
    if (header_.version == 2) {
        header_.images = r.enumeration<CaptureImages>(2, "image mode");
        r.zero(r.u8("header padding"), "header padding");
        r.zero(r.u16("header padding"), "header padding");
        header_.every = r.u32("image interval");
        if (r.error.empty() && (header_.every == 0 || header_.every > kMaxFrames)) r.error = "image interval " + std::to_string(header_.every) + " out of range";
    }
    if (r.error.empty() && facing > 1) r.error = "facing " + std::to_string(facing) + " out of range";
    if (r.error.empty() && header_.display_rotation > 3) r.error = "display rotation " + std::to_string(header_.display_rotation) + " out of range";
    if (header_.version == 1) (void)r.bounded(header_.frames, kMaxFrames, "frame count");
    if (!r.error.empty()) return fail(error, r.error);
    at_ = r.at;
    return Status::Ok;
}

Status RecordingReader::next(RecordKind& kind, std::string& error) {
    kind = RecordKind::End;
    if (failed_) return fail(error, error.empty() ? "the recording failed to read before" : error);
    if (done_) return Status::Ok;
    if (pending_taps_) {
        pending_taps_ = false;
        kind = RecordKind::Taps;
        return Status::Ok;
    }
    taps_.clear();
    if (header_.version == 1) {
        if (frames_read_ == header_.frames) {
            if (at_ != bytes_.size()) return fail(error, std::to_string(bytes_.size() - at_) + " bytes after the last frame");
            done_ = true;
            return Status::Ok;
        }
        Reader r{bytes_.subspan(at_), 0, {}, at_};
        const std::int64_t previous = frame_.frame.timestamp_ns;
        frame_.frame = {};
        if (!read_frame_v1(r, frame_, taps_)) return fail(error, r.error);
        frame_.frame.view_width = header_.view_width;
        frame_.frame.view_height = header_.view_height;
        if (frame_.frame.timestamp_ns < 0 || frame_.frame.timestamp_ns > kMaxTimestampNs) return fail(error, "frame " + std::to_string(frames_read_) + " has a timestamp out of range");
        if (frames_read_ > 0 && frame_.frame.timestamp_ns < previous) return fail(error, "frame " + std::to_string(frames_read_) + " goes back in time");
        at_ += r.at;
        ++frames_read_;
        pending_taps_ = !taps_.empty();
        kind = RecordKind::Frame;
        return Status::Ok;
    }
    if (at_ == bytes_.size()) return fail(error, "truncated at byte " + std::to_string(at_) + ": no footer after " + std::to_string(frames_read_) + " frames");
    Reader h{bytes_.subspan(at_), 0, {}, at_};
    const std::uint8_t type = h.u8("record type");
    h.zero(h.u8("record padding"), "record padding");
    h.zero(h.u16("record padding"), "record padding");
    const std::uint32_t length = h.u32("record length");
    if (!h.error.empty()) return fail(error, h.error);
    if (!h.need(length, "a record")) return fail(error, h.error);
    Reader r{bytes_.subspan(at_ + kRecordHeader, length), 0, {}, at_ + kRecordHeader};
    switch (type) {
    case static_cast<std::uint8_t>(RecordKind::Frame): {
        if (frames_read_ >= kMaxFrames) return fail(error, "frame count over the limit " + std::to_string(kMaxFrames));
        const std::uint64_t previous_index = frame_.frame.index;
        const std::int64_t previous_time = frame_.frame.timestamp_ns;
        frame_.frame = {};
        frame_.frame.index = r.u64("frame index");
        read_frame_fields(r, frame_.frame);
        CameraSensor& s = frame_.frame.sensor;
        s.present = r.u8("sensor flags");
        if (r.error.empty() && s.present > 7) r.error = "sensor flags " + std::to_string(s.present) + " out of range";
        r.zero(r.u8("sensor padding"), "sensor padding");
        r.zero(r.u16("sensor padding"), "sensor padding");
        s.physical = r.pose("physical pose");
        s.exposure_ns = r.i64("exposure");
        s.rolling_shutter_skew_ns = r.i64("rolling shutter skew");
        if (r.error.empty() && (s.exposure_ns < 0 || s.rolling_shutter_skew_ns < 0 || s.exposure_ns > kMaxTimestampNs || s.rolling_shutter_skew_ns > kMaxTimestampNs))
            r.error = "an exposure or skew out of range";
        if (r.error.empty() && (((s.present & kSensorPose) == 0 && !same_bits(s.physical, Pose{})) || ((s.present & kSensorExposure) == 0 && s.exposure_ns != 0) ||
                                ((s.present & kSensorSkew) == 0 && s.rolling_shutter_skew_ns != 0)))
            r.error = "sensor data without its flag";
        if (!read_image(r, frame_) || !read_planes_points(r, frame_)) return fail(error, r.error);
        if ((frame_.image_width == 0) != (frame_.image_height == 0)) return fail(error, "an image of " + std::to_string(frame_.image_width) + "x" + std::to_string(frame_.image_height));
        const std::uint32_t anchors = r.u32("anchor count");
        if (!r.bounded(anchors, kMaxRecordedAnchors, "anchor count") || !r.need(static_cast<std::size_t>(anchors) * 48, "anchors")) return fail(error, r.error);
        frame_.anchors.resize(anchors);
        for (AnchorInfo& a : frame_.anchors) {
            a.id = r.u64("anchor id");
            a.trackable = r.u64("anchor trackable");
            a.tracking = r.enumeration<TrackingState>(2, "anchor tracking");
            r.zero(r.u8("anchor padding"), "anchor padding");
            r.zero(r.u16("anchor padding"), "anchor padding");
            a.pose = r.pose("anchor pose");
        }
        if (r.error.empty() && r.at != length) r.error = std::to_string(length - r.at) + " bytes left in a frame record";
        if (r.error.empty() && any_frame_ && frame_.frame.index <= previous_index) r.error = "frame index " + std::to_string(frame_.frame.index) + " does not increase";
        if (r.error.empty() && (frame_.frame.timestamp_ns < 0 || frame_.frame.timestamp_ns > kMaxTimestampNs)) r.error = "frame " + std::to_string(frames_read_) + " has a timestamp out of range";
        if (r.error.empty() && any_frame_ && frame_.frame.timestamp_ns < previous_time) r.error = "frame " + std::to_string(frames_read_) + " goes back in time";
        if (!r.error.empty()) return fail(error, r.error);
        frame_.frame.view_width = header_.view_width;
        frame_.frame.view_height = header_.view_height;
        any_frame_ = true;
        last_gap_ = 0;
        ++frames_read_;
        ++seen_.frames;
        kind = RecordKind::Frame;
        break;
    }
    case static_cast<std::uint8_t>(RecordKind::Taps):
    case static_cast<std::uint8_t>(RecordKind::Detections):
    case static_cast<std::uint8_t>(RecordKind::Imu): {
        if (!any_frame_) return fail(error, "a " + std::string(kind_name(type)) + " record before the first frame");
        if (type <= last_gap_) return fail(error, "a " + std::string(kind_name(type)) + " record out of order after frame " + std::to_string(frames_read_ - 1));
        last_gap_ = type;
        if (type == static_cast<std::uint8_t>(RecordKind::Taps)) {
            if (!read_taps(r, taps_, kMaxTaps)) return fail(error, r.error);
            if (taps_.empty()) r.error = "an empty taps record";
            kind = RecordKind::Taps;
        } else if (type == static_cast<std::uint8_t>(RecordKind::Detections)) {
            const std::uint32_t n = r.u32("detection count");
            if (!r.bounded(n, kMaxDetectionsPerRecord, "detection count") || !r.need(static_cast<std::size_t>(n) * 52, "detections")) return fail(error, r.error);
            if (n == 0) r.error = "an empty detections record";
            detections_.resize(n);
            for (Detection& d : detections_) {
                d.frame_timestamp_ns = r.i64("detection frame");
                d.id = r.u32("marker id");
                d.hamming = r.u8("hamming");
                r.zero(r.u8("detection padding"), "detection padding");
                r.zero(r.u16("detection padding"), "detection padding");
                d.margin = r.finite("decision margin");
                for (Vec2& c : d.corners) c = {r.finite("corner"), r.finite("corner")};
                if (r.error.empty() && d.frame_timestamp_ns > frame_.frame.timestamp_ns) r.error = "a detection of a frame after the last one written";
                if (r.error.empty() && d.frame_timestamp_ns < 0) r.error = "a detection with a negative frame timestamp";
            }
            seen_.detections += n;
            kind = RecordKind::Detections;
        } else {
            const std::uint32_t n = r.u32("imu count");
            if (!r.bounded(n, kMaxImuPerRecord, "imu count") || !r.need(static_cast<std::size_t>(n) * 24, "imu samples")) return fail(error, r.error);
            if (n == 0) r.error = "an empty imu record";
            imu_.resize(n);
            for (ImuSample& s : imu_) {
                s.kind = r.enumeration<ImuKind>(1, "imu kind");
                r.zero(r.u8("imu padding"), "imu padding");
                r.zero(r.u16("imu padding"), "imu padding");
                s.timestamp_ns = r.i64("imu timestamp");
                s.value = {r.finite("imu value"), r.finite("imu value"), r.finite("imu value")};
                if (r.error.empty() && (s.timestamp_ns < 0 || s.timestamp_ns > kMaxTimestampNs)) r.error = "an imu timestamp out of range";
                if (!r.error.empty()) break;
                std::int64_t& last = last_imu_[static_cast<std::size_t>(s.kind)];
                if (s.timestamp_ns < last) r.error = "an imu sample goes back in time";
                last = s.timestamp_ns;
            }
            seen_.imu += n;
            kind = RecordKind::Imu;
        }
        if (r.error.empty() && r.at != length) r.error = std::to_string(length - r.at) + " bytes left in a " + std::string(kind_name(type)) + " record";
        if (!r.error.empty()) return fail(error, r.error);
        break;
    }
    case static_cast<std::uint8_t>(RecordKind::Footer): {
        if (length != kFooterBytes) return fail(error, "a footer of " + std::to_string(length) + " bytes");
        RecordingFooter& f = footer_;
        f.frames = r.u64("footer");
        f.frames_dropped = r.u64("footer");
        f.imu = r.u64("footer");
        f.imu_dropped = r.u64("footer");
        f.detections = r.u64("footer");
        f.detections_dropped = r.u64("footer");
        f.taps_dropped = r.u64("footer");
        if (f.frames != seen_.frames || f.imu != seen_.imu || f.detections != seen_.detections)
            return fail(error, "the footer counts " + std::to_string(f.frames) + " frames, " + std::to_string(f.imu) + " imu samples and " + std::to_string(f.detections) +
                                   " detections, the file holds " + std::to_string(seen_.frames) + ", " + std::to_string(seen_.imu) + " and " + std::to_string(seen_.detections));
        if (at_ + kRecordHeader + length != bytes_.size()) return fail(error, std::to_string(bytes_.size() - at_ - kRecordHeader - length) + " bytes after the footer");
        done_ = true;
        kind = RecordKind::Footer;
        break;
    }
    default: return fail(error, "unknown record type " + std::to_string(type) + " at byte " + std::to_string(at_));
    }
    at_ += kRecordHeader + length;
    return Status::Ok;
}

Status decode_recording(std::span<const std::uint8_t> bytes, Recording& out, std::string& error) {
    out = {};
    RecordingReader reader;
    if (const Status s = reader.open(bytes, error); s != Status::Ok) return s;
    const RecordingHeader& h = reader.header();
    Recording r;
    r.version = h.version;
    r.camera = h.camera;
    r.view_width = h.view_width;
    r.view_height = h.view_height;
    r.display_rotation = h.display_rotation;
    r.images = h.images;
    r.every = h.every;
    if (h.version == 1) r.frames.reserve(std::min<std::size_t>(h.frames, bytes.size() / 64 + 1));
    for (;;) {
        RecordKind kind = RecordKind::End;
        if (const Status s = reader.next(kind, error); s != Status::Ok) return s;
        if (kind == RecordKind::End) break;
        switch (kind) {
        case RecordKind::Frame: r.frames.push_back(reader.frame()); break;
        case RecordKind::Taps: r.frames.back().taps.assign(reader.taps().begin(), reader.taps().end()); break;
        case RecordKind::Detections: r.frames.back().detections.assign(reader.detections().begin(), reader.detections().end()); break;
        case RecordKind::Imu: r.frames.back().imu.assign(reader.imu().begin(), reader.imu().end()); break;
        case RecordKind::Footer: r.footer = reader.footer(); break;
        case RecordKind::End: break;
        }
    }
    out = std::move(r);
    return Status::Ok;
}

Status read_recording(std::string_view path, Recording& out, std::string& error) {
    platform::MappedFile map;
    if (!map.open(path)) { error = "cannot read " + std::string(path); return Status::Io; }
    return decode_recording(map.bytes(), out, error);
}

Status write_recording(std::string_view path, const Recording& r) { return platform::write_file(path, encode_recording(r)) ? Status::Ok : Status::Io; }

// ---- the streaming writer

RecordingWriter::~RecordingWriter() { (void)close(); }

Status RecordingWriter::open(std::string_view path, const RecordingHeader& header, std::size_t queue_bytes) {
    if (open_) return Status::InvalidArgument;
    if (platform::exists(path) && !platform::remove_file(path)) return Status::Io;
    if (!file_.open(path)) return Status::Io;
    std::vector<std::uint8_t> head;
    Writer w{head};
    RecordingHeader h = header;
    h.version = kRecordingVersion;
    write_header(w, h);
    if (!file_.write(std::string_view(reinterpret_cast<const char*>(head.data()), head.size()))) {
        file_.close();
        return Status::Io;
    }
    stats_ = {};
    written_bytes_ = head.size();
    stats_.bytes = written_bytes_;
    queue_limit_ = std::max<std::size_t>(queue_bytes, 1);
    queued_bytes_ = 0;
    frame_written_ = failed_ = false;
    written_time_ = 0;
    written_imu_time_[0] = written_imu_time_[1] = 0;
    written_frames_ = written_imu_ = written_detections_ = 0;
    gap_tap_count_ = 0;
    stopping_ = false;  // before the thread starts, which reads it under mutex_
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{256} << 10, &RecordingWriter::run, this, thread_)) {
        file_.close();
        core::emit(core::Severity::Error, "ar", "the recording's writer thread did not start");
        return Status::Io;
    }
    open_ = true;
    return Status::Ok;
}

std::vector<std::uint8_t> RecordingWriter::buffer() {
    const std::lock_guard lock(mutex_);
    if (pool_.empty()) return {};
    std::vector<std::uint8_t> b = std::move(pool_.back());
    pool_.pop_back();
    return b;
}

bool RecordingWriter::push_locked(Item&& item, std::size_t size, bool& wake) {
    if (stats_.io_failed || queued_bytes_ + size > queue_limit_) {
        if (item.kind == ItemKind::Frame && pool_.size() < kPoolBuffers) pool_.push_back(std::move(item.bytes));
        if (item.token != nullptr) orphans_.push_back(item.token);
        return false;
    }
    wake = wake || (queued_bytes_ < kWakeBytes && queued_bytes_ + size >= kWakeBytes);
    queued_bytes_ += size;
    queue_.push_back(std::move(item));
    return true;
}

bool RecordingWriter::push(Item&& item, std::size_t size) {
    bool wake = false, ok = false;
    {
        const std::lock_guard lock(mutex_);
        ok = push_locked(std::move(item), size, wake);
    }
    if (wake) wake_.notify_one();
    return ok;
}

void RecordingWriter::set_sensor_resolver(SensorResolver resolver, void* user) noexcept {
    resolver_ = resolver;
    resolver_user_ = user;
}

std::uint32_t RecordingWriter::sensor_tokens() const {
    const std::lock_guard lock(mutex_);
    return tokens_;
}

void RecordingWriter::resolve(void* token, std::vector<std::uint8_t>* payload) {
    if (token == nullptr) return;
    if (resolver_ == nullptr) return;
    CameraSensor got;
    resolver_(resolver_user_, token, payload != nullptr ? &got : nullptr);
    {
        const std::lock_guard lock(mutex_);
        tokens_ -= tokens_ > 0 ? 1u : 0u;
    }
    if (payload == nullptr || payload->size() < sensor_offset() + kSensorBytes) return;
    std::uint8_t* at = payload->data() + sensor_offset();
    at[0] = static_cast<std::uint8_t>(at[0] | (got.present & (kSensorExposure | kSensorSkew)));
    const auto put = [&](std::size_t offset, std::int64_t v) {
        const auto u = static_cast<std::uint64_t>(v);
        for (int i = 0; i < 8; ++i) at[offset + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(u >> (8 * i));
    };
    if ((got.present & kSensorExposure) != 0) put(32, got.exposure_ns);
    if ((got.present & kSensorSkew) != 0) put(40, got.rolling_shutter_skew_ns);
}

std::vector<std::uint8_t> RecordingWriter::submit(std::vector<std::uint8_t>&& payload, bool image, std::vector<ImuSample>& samples, std::uint64_t imu_dropped,
                                                  void* sensor_token) {
    std::vector<std::uint8_t> next;
    if (!open_) {
        samples.clear();
        if (sensor_token != nullptr && resolver_ != nullptr) resolver_(resolver_user_, sensor_token, nullptr);
        return next;
    }
    const std::size_t n = samples.size();
    Item imu;
    imu.kind = ItemKind::Imu;
    imu.imu.swap(samples);
    imu.count = static_cast<std::uint32_t>(n);
    Item frame;
    frame.kind = ItemKind::Frame;
    const std::size_t size = payload.size() + kRecordHeader;
    frame.bytes = std::move(payload);
    frame.token = sensor_token;
    frame.image = image;
    bool wake = false;
    {
        const std::lock_guard lock(mutex_);
        if (sensor_token != nullptr) ++tokens_;
        if (n > 0) {
            if (push_locked(std::move(imu), n * 24, wake)) stats_.imu += n;
            else imu_dropped += n;
        }
        stats_.imu_dropped += imu_dropped;
        if (push_locked(std::move(frame), size, wake)) {
            ++stats_.frames;
            if (image) ++stats_.images;
        } else {
            ++stats_.frames_dropped;
        }
        if (!pool_.empty()) {
            next = std::move(pool_.back());
            pool_.pop_back();
        }
    }
    if (wake) wake_.notify_one();
    samples.clear();
    return next;
}

bool RecordingWriter::submit_frame(std::vector<std::uint8_t>&& payload, bool image) {
    if (!open_) return false;
    Item item;
    item.kind = ItemKind::Frame;
    const std::size_t size = payload.size() + kRecordHeader;
    item.bytes = std::move(payload);
    item.image = image;
    if (push(std::move(item), size)) {
        const std::lock_guard lock(mutex_);
        ++stats_.frames;
        if (image) ++stats_.images;
        return true;
    }
    const std::lock_guard lock(mutex_);
    ++stats_.frames_dropped;
    return false;
}

void RecordingWriter::submit_taps(std::span<const Tap> taps) {
    if (!open_ || taps.empty()) return;
    Item item;
    item.kind = ItemKind::Taps;
    Writer w{item.bytes};
    write_taps(w, taps);
    item.count = static_cast<std::uint32_t>(taps.size());
    const std::size_t size = item.bytes.size();
    if (!push(std::move(item), size)) {
        const std::lock_guard lock(mutex_);
        stats_.taps_dropped += taps.size();
    }
}

void RecordingWriter::submit_detections(std::span<const Detection> detections) {
    if (!open_ || detections.empty()) return;
    Item item;
    item.kind = ItemKind::Detections;
    item.detections.assign(detections.begin(), detections.end());
    item.count = static_cast<std::uint32_t>(detections.size());
    if (!push(std::move(item), detections.size() * 52)) {
        const std::lock_guard lock(mutex_);
        stats_.detections_dropped += detections.size();
    } else {
        const std::lock_guard lock(mutex_);
        stats_.detections += detections.size();
    }
}

void RecordingWriter::submit_imu(std::vector<ImuSample>& samples, std::uint64_t dropped) {
    if (!open_) return;
    const std::size_t n = samples.size();
    if (n > 0) {
        Item item;
        item.kind = ItemKind::Imu;
        item.imu.swap(samples);
        item.count = static_cast<std::uint32_t>(n);
        if (!push(std::move(item), n * 24)) dropped += n;
        else {
            const std::lock_guard lock(mutex_);
            stats_.imu += n;
        }
    }
    samples.clear();
    if (dropped > 0) {
        const std::lock_guard lock(mutex_);
        stats_.imu_dropped += dropped;
    }
}

void RecordingWriter::run(void* self) {
    platform::set_current_thread_name("jage-ar-capture");
    static_cast<RecordingWriter*>(self)->loop();
}

void RecordingWriter::flush_out() {
    if (out_.empty()) return;
    if (!failed_) {
        if (file_.write(std::string_view(reinterpret_cast<const char*>(out_.data()), out_.size()))) written_bytes_ += out_.size();
        else failed_ = true;
    }
    out_.clear();
}

void RecordingWriter::write_record(RecordKind kind, std::span<const std::uint8_t> payload) {
    Writer w{out_};
    begin_record(w, kind, payload.size());
    if (payload.size() >= kDirectBytes) {
        flush_out();
        if (!failed_) {
            if (file_.write(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()))) written_bytes_ += payload.size();
            else failed_ = true;
        }
        return;
    }
    out_.insert(out_.end(), payload.begin(), payload.end());
    if (out_.size() >= kFlushBytes) flush_out();
}

void RecordingWriter::flush_gap() {
    std::vector<std::uint8_t> payload;
    if (gap_tap_count_ > 0) {
        Writer w{payload};
        w.u32(gap_tap_count_);
        payload.insert(payload.end(), gap_taps_.begin(), gap_taps_.end());
        write_record(RecordKind::Taps, payload);
        gap_taps_.clear();
        gap_tap_count_ = 0;
    }
    if (!gap_detections_.empty()) {
        payload.clear();
        Writer w{payload};
        w.u32(static_cast<std::uint32_t>(gap_detections_.size()));
        for (const Detection& d : gap_detections_) write_detection(w, d);
        write_record(RecordKind::Detections, payload);
        written_detections_ += gap_detections_.size();
        gap_detections_.clear();
    }
    if (!gap_imu_.empty()) {
        payload.clear();
        Writer w{payload};
        w.u32(static_cast<std::uint32_t>(gap_imu_.size()));
        for (const ImuSample& s : gap_imu_) write_imu(w, s);
        write_record(RecordKind::Imu, payload);
        written_imu_ += gap_imu_.size();
        gap_imu_.clear();
    }
}

void RecordingWriter::loop() {
    std::deque<Item> batch;
    for (bool stop = false; !stop;) {
        {
            std::unique_lock lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(10), [this] { return stopping_ || queued_bytes_ >= kWakeBytes; });
            batch.swap(queue_);
        }
        std::vector<void*> orphans;
        {
            const std::lock_guard lock(mutex_);
            orphans.swap(orphans_);
        }
        for (void* t : orphans) resolve(t, nullptr);
        std::size_t done_bytes = 0;
        std::uint64_t over_imu = 0, over_detections = 0, over_taps = 0, over_frames = 0, over_images = 0;
        for (Item& it : batch) {
            switch (it.kind) {
            case ItemKind::Frame: {
                done_bytes += it.bytes.size() + kRecordHeader;
                // the reader refuses a frame that goes back in time (a looped replay starts over), so it is dropped and counted
                std::int64_t t = -1;
                if (it.bytes.size() >= 16) {
                    std::uint64_t u = 0;
                    for (std::size_t i = 0; i < 8; ++i) u |= static_cast<std::uint64_t>(it.bytes[8 + i]) << (8 * i);
                    t = static_cast<std::int64_t>(u);
                }
                if (t < 0 || t > kMaxTimestampNs || (frame_written_ && t < written_time_)) {
                    resolve(it.token, nullptr);
                    ++over_frames;
                    over_images += it.image ? 1 : 0;
                } else {
                    resolve(it.token, &it.bytes);
                    if (frame_written_) flush_gap();
                    write_record(RecordKind::Frame, it.bytes);
                    frame_written_ = true;
                    written_time_ = t;
                    ++written_frames_;
                }
                const std::lock_guard lock(mutex_);
                if (pool_.size() < kPoolBuffers) pool_.push_back(std::move(it.bytes));
                break;
            }
            case ItemKind::Taps:
                done_bytes += it.bytes.size();
                if (!frame_written_ || gap_tap_count_ + it.count > kMaxTaps) { over_taps += it.count; break; }
                gap_taps_.insert(gap_taps_.end(), it.bytes.begin(), it.bytes.end());
                gap_tap_count_ += it.count;
                break;
            case ItemKind::Detections:
                done_bytes += it.detections.size() * 52;
                // a detection of a frame the writer dropped, or with a value the reader refuses, is dropped and counted
                for (const Detection& d : it.detections) {
                    bool finite = std::isfinite(d.margin);
                    for (const Vec2& c : d.corners) finite = finite && std::isfinite(c.x) && std::isfinite(c.y);
                    if (!frame_written_ || !finite || d.frame_timestamp_ns < 0 || d.frame_timestamp_ns > written_time_ || gap_detections_.size() >= kMaxDetectionsPerRecord)
                        ++over_detections;
                    else
                        gap_detections_.push_back(d);
                }
                break;
            case ItemKind::Imu:
                done_bytes += it.imu.size() * 24;
                for (const ImuSample& m : it.imu) {
                    const std::size_t k = m.kind == ImuKind::Gyroscope ? 1 : 0;
                    const bool finite = std::isfinite(m.value.x) && std::isfinite(m.value.y) && std::isfinite(m.value.z);
                    if (!finite || static_cast<std::uint8_t>(m.kind) > 1 || m.timestamp_ns < written_imu_time_[k] || m.timestamp_ns > kMaxTimestampNs || gap_imu_.size() >= kMaxImuPerRecord) {
                        ++over_imu;
                    } else {
                        gap_imu_.push_back(m);
                        written_imu_time_[k] = m.timestamp_ns;
                    }
                }
                break;
            case ItemKind::Stop: stop = true; break;
            }
        }
        batch.clear();
        flush_out();
        const std::lock_guard lock(mutex_);
        queued_bytes_ -= std::min(queued_bytes_, done_bytes);
        stats_.bytes = written_bytes_;
        stats_.imu_dropped += over_imu;
        stats_.imu -= std::min<std::uint64_t>(stats_.imu, over_imu);
        stats_.detections_dropped += over_detections;
        stats_.detections -= std::min<std::uint64_t>(stats_.detections, over_detections);
        stats_.taps_dropped += over_taps;
        stats_.frames_dropped += over_frames;
        stats_.frames -= std::min<std::uint64_t>(stats_.frames, over_frames);
        stats_.images -= std::min<std::uint64_t>(stats_.images, over_images);
        if (failed_) stats_.io_failed = true;
    }
}

Status RecordingWriter::close() {
    if (!open_) return Status::Ok;
    {
        const std::lock_guard lock(mutex_);
        Item stop;
        stop.kind = ItemKind::Stop;
        queue_.push_back(std::move(stop));
        stopping_ = true;
    }
    wake_.notify_one();
    platform::join_thread(thread_);
    open_ = false;
    std::vector<void*> orphans;
    {
        const std::lock_guard lock(mutex_);
        orphans.swap(orphans_);
    }
    for (void* t : orphans) resolve(t, nullptr);
    RecordingFooter f;
    {
        const std::lock_guard lock(mutex_);
        if (!frame_written_) {
            stats_.imu_dropped += gap_imu_.size();
            stats_.detections_dropped += gap_detections_.size();
            stats_.taps_dropped += gap_tap_count_;
            stats_.imu -= std::min<std::uint64_t>(stats_.imu, gap_imu_.size());
            stats_.detections -= std::min<std::uint64_t>(stats_.detections, gap_detections_.size());
            gap_imu_.clear();
            gap_detections_.clear();
            gap_taps_.clear();
            gap_tap_count_ = 0;
        }
    }
    flush_gap();
    {
        const std::lock_guard lock(mutex_);
        f.frames = written_frames_;
        f.frames_dropped = stats_.frames_dropped;
        f.imu = written_imu_;
        f.imu_dropped = stats_.imu_dropped;
        f.detections = written_detections_;
        f.detections_dropped = stats_.detections_dropped;
        f.taps_dropped = stats_.taps_dropped;
    }
    Writer w{out_};
    write_footer(w, f);
    flush_out();
    if (!failed_ && !file_.sync()) failed_ = true;
    file_.close();
    const std::lock_guard lock(mutex_);
    stats_.bytes = written_bytes_;
    stats_.io_failed = failed_;
    queue_.clear();
    pool_.clear();
    return failed_ ? Status::Io : Status::Ok;
}

void RecordingWriter::note_dropped(std::uint64_t taps, std::uint64_t detections) {
    const std::lock_guard lock(mutex_);
    stats_.taps_dropped += taps;
    stats_.detections_dropped += detections;
}

CaptureStats RecordingWriter::stats() const {
    const std::lock_guard lock(mutex_);
    return stats_;
}

// ---- the synthetic orbit

Recording synthesize_recording(const SynthesisOptions& o) {
    Recording r;
    r.version = o.version == 1 ? 1 : kRecordingVersion;
    r.camera = {o.image_width, o.image_height, o.view_height, o.view_width, o.fps, o.fps, Facing::Back};
    r.view_width = o.view_width;
    r.view_height = o.view_height;
    r.images = o.images ? CaptureImages::Full : CaptureImages::None;
    const Intrinsics intrinsics{static_cast<float>(o.image_width) * 0.875f, static_cast<float>(o.image_width) * 0.875f, static_cast<float>(o.image_width) * 0.50625f,
                                static_cast<float>(o.image_height) * 0.49166667f, o.image_width, o.image_height};
    // the lens a device gives: the intrinsics through the view's crop, so the scene meets the image
    Vec2 uv[4];
    background_uvs(r.display_rotation, o.view_width, o.view_height, o.image_width, o.image_height, Facing::Back, uv);
    Lens lens;
    if (!lens_from_corners(intrinsics, uv, lens)) lens = {};
    const Vec3 target{0, 0.3f, 0};
    const std::int64_t interval = 1000000000 / static_cast<std::int64_t>(std::max(1u, o.fps));
    const Orbit orbit{1.0, static_cast<double>(std::max(1u, o.fps)), static_cast<double>(std::max(1u, o.frames))};
    for (std::uint32_t k = 0; k < o.frames; ++k) {
        RecordedFrame rf;
        Frame& f = rf.frame;
        f.timestamp_ns = 1000000000 + static_cast<std::int64_t>(k) * interval;
        f.tracking = k < 2 || k == 20 ? TrackingState::Paused : TrackingState::Tracking;
        f.failure = k < 2 ? TrackingFailure::InsufficientFeatures : k == 20 ? TrackingFailure::ExcessiveMotion : TrackingFailure::None;
        const double a = static_cast<double>(k) * 3.14159265358979323846 / (2 * static_cast<double>(std::max(1u, o.frames)));
        f.camera = look_at({static_cast<float>(2 * core::detmath::cos(a)), 1.4f, static_cast<float>(2 * core::detmath::sin(a))}, target);
        if (r.version >= 2) {
            const double t = static_cast<double>(f.timestamp_ns) / 1e9;
            f.index = k + 1;
            f.camera.rotation = to_quat(orbit.camera(t));
            f.sensor.present = kSensorPose | kSensorExposure | kSensorSkew;
            f.sensor.physical = {f.camera.position, to_quat(orbit.physical(t))};
            f.sensor.exposure_ns = 4000000 + static_cast<std::int64_t>(k % 5) * 1000000;
            f.sensor.rolling_shutter_skew_ns = 16000000;
        }
        f.lens = lens;
        f.intrinsics = intrinsics;
        f.light = {true, 0.5f + 0.01f * static_cast<float>(k), {0.95f, 1, 1.05f}};
        f.thermal = {ThermalStatus::None, 0.4f + 0.005f * static_cast<float>(k)};
        f.view_width = o.view_width;
        f.view_height = o.view_height;
        if (o.images || r.version == 1) {
            rf.image_width = o.image_width;
            rf.image_height = o.image_height;
            rf.luminance.resize(static_cast<std::size_t>(o.image_width) * o.image_height);
            for (std::uint32_t y = 0; y < o.image_height; ++y)
                for (std::uint32_t x = 0; x < o.image_width; ++x) rf.luminance[y * o.image_width + x] = static_cast<std::uint8_t>((x * 16 + y * 8 + k * 5) & 0xFF);
        }
        Plane floor;
        floor.id = 1;
        floor.center.position = {k >= 16 ? 0.02f : 0.0f, 0, 0};
        floor.extent_x = floor.extent_z = 5;
        floor.polygon = octagon(2.5f);
        rf.planes.push_back(floor);
        if (k >= 8) {
            Plane table;
            table.id = 2;
            table.center.position = {0.8f, 0.75f, -0.6f};
            table.extent_x = table.extent_z = 0.8f;
            table.polygon = {{-0.4f, -0.4f}, {0.4f, -0.4f}, {0.4f, 0.4f}, {-0.4f, 0.4f}};
            rf.planes.push_back(table);
        }
        const float corners[8][3] = {{1.2f, 0, 1.1f}, {-1.3f, 0, 0.9f}, {-1.0f, 0, -1.4f}, {1.5f, 0, -0.7f}, {0.4f, 0.75f, -0.2f}, {1.2f, 0.75f, -0.2f}, {1.2f, 0.75f, -1.0f}, {0.4f, 0.75f, -1.0f}};
        for (std::uint32_t i = 0; i < 8; ++i) rf.points.push_back({100 + i, {corners[i][0], corners[i][1], corners[i][2]}, 0.8f});
        if (k == 10 || k == 18) {
            Tap t;
            t.screen = k == 10 ? Vec2{static_cast<float>(o.view_width) * 0.5f, static_cast<float>(o.view_height) * 0.625f}
                               : Vec2{static_cast<float>(o.view_width) * 0.25f, static_cast<float>(o.view_height) * 0.78125f};
            cast_hits(f, rf.planes, rf.points, t.screen, t.hits);
            rf.taps.push_back(std::move(t));
        }
        r.frames.push_back(std::move(rf));
    }
    if (r.version >= 2 && o.imu_hz > 0 && !r.frames.empty()) {
        // the samples of the shaken camera from the first frame to one interval past the last, stamped offset ahead, each after the last frame before it
        const std::int64_t period = 1000000000 / static_cast<std::int64_t>(o.imu_hz);
        const std::int64_t first = r.frames.front().frame.timestamp_ns, end = r.frames.back().frame.timestamp_ns + interval;
        std::size_t gap = 0;
        for (std::int64_t t = first; t < end; t += period) {
            const std::int64_t stamp = t + o.imu_offset_ns;
            while (gap + 1 < r.frames.size() && r.frames[gap + 1].frame.timestamp_ns <= stamp) ++gap;
            Vec3 gyro, accel;
            orbit_imu(orbit, static_cast<double>(t) / 1e9, gyro, accel);
            r.frames[gap].imu.push_back({ImuKind::Accelerometer, stamp, accel});
            r.frames[gap].imu.push_back({ImuKind::Gyroscope, stamp, gyro});
        }
    }
    return r;
}

}  // namespace jage::ar
