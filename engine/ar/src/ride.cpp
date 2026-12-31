// Synthetic rides: markers painted by homography with exposure blur and rotational shake; shake added to real recordings (manual 40).
#include "jage/core/saturate.hpp"
#include "jage/ar/ride.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>
#include <map>

#include "jage/ar/backend.hpp"
#include "jage/ar/inspect.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"

namespace jage::ar {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kGravity = 9.80665;
constexpr double kNear = 0.05;

struct V3 {
    double x = 0, y = 0, z = 0;
};
struct Q {
    double x = 0, y = 0, z = 0, w = 1;
};
Q mul(const Q& a, const Q& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Q conj(const Q& q) { return {-q.x, -q.y, -q.z, q.w}; }
V3 rot(const Q& q, const V3& v) {
    const Q r = mul(mul(q, Q{v.x, v.y, v.z, 0}), conj(q));
    return {r.x, r.y, r.z};
}
Q axis_angle(double x, double y, double z, double angle) {
    const double s = core::detmath::sin(angle / 2);
    return {x * s, y * s, z * s, core::detmath::cos(angle / 2)};
}
// exp of a rotation vector
Q from_vector(const V3& r) {
    const double a = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z);
    if (a < 1e-12) return {r.x / 2, r.y / 2, r.z / 2, 1};
    return axis_angle(r.x / a, r.y / a, r.z / a, a);
}
double D(float v) { return static_cast<double>(v); }
Q qd(Quat q) { return {D(q.x), D(q.y), D(q.z), D(q.w)}; }
Quat qf(const Q& q) { return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w)}; }
V3 vd(Vec3 v) { return {D(v.x), D(v.y), D(v.z)}; }
Vec3 vf(const V3& v) { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
V3 sub(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 add(const V3& a, const V3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

// the sensor's image is a quarter turn from the portrait display: display = sensor * turn
const Q kDisplayFromSensor = axis_angle(0, 0, 1, kPi / 2);

// Body rate of an orientation function by a central difference: 2 conj(q) dq/dt.
template <typename F> V3 body_rate(const F& orientation, double t) {
    constexpr double h = 1e-4;
    const Q q = orientation(t), a = orientation(t - h), b = orientation(t + h);
    const Q d = mul(conj(q), Q{(b.x - a.x) / (2 * h), (b.y - a.y) / (2 * h), (b.z - a.z) / (2 * h), (b.w - a.w) / (2 * h)});
    return {2 * d.x, 2 * d.y, 2 * d.z};
}

// Where a sensor-camera direction lands in the image, pixel (x, y) centred at (x, y); false behind the camera.
bool project(const Intrinsics& k, const V3& c, double& u, double& v) {
    if (c.z > -1e-9) return false;
    u = D(k.cx) + D(k.fx) * c.x / -c.z;
    v = D(k.cy) - D(k.fy) * c.y / -c.z;
    return true;
}
V3 ray(const Intrinsics& k, double u, double v) { return {(u - D(k.cx)) / D(k.fx), -(v - D(k.cy)) / D(k.fy), -1}; }

std::uint64_t mix64(std::uint64_t z) {
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

struct Painter {
    const MarkerBitmap* bitmap = nullptr;
    double bx0 = 0, by0 = 0, per_x = 1, per_y = 1;  // the black square's origin and pixels per metre
    double half = 0;
    Q marker_inv;
    V3 marker_at;
};

// The image-to-bitmap homography for one camera pose: bitmap (x, y) * w = N (u, v, 1); w <= 0 behind the ray.
struct Homography {
    double n[9]{};
    bool map(double u, double v, double& x, double& y) const {
        const double w = n[6] * u + n[7] * v + n[8];
        if (!(w > 1e-12)) return false;
        x = (n[0] * u + n[1] * v + n[2]) / w;
        y = (n[3] * u + n[4] * v + n[5]) / w;
        return true;
    }
};

Homography homography(const Painter& p, const Intrinsics& k, const Q& sensor, const V3& at) {
    // the ray in the marker's frame: d_m = M d(u, v) with d(u, v) = A (u, v, 1)
    const Q m = mul(p.marker_inv, sensor);
    const V3 ex = rot(m, {1, 0, 0}), ey = rot(m, {0, 1, 0}), ez = rot(m, {0, 0, 1});
    const double a[9] = {1 / D(k.fx), 0, -D(k.cx) / D(k.fx), 0, -1 / D(k.fy), D(k.cy) / D(k.fy), 0, 0, -1};
    double b[9];
    for (int r = 0; r < 3; ++r) {
        const V3 row{r == 0 ? ex.x : r == 1 ? ex.y : ex.z, r == 0 ? ey.x : r == 1 ? ey.y : ey.z, r == 0 ? ez.x : r == 1 ? ez.y : ez.z};
        for (int c = 0; c < 3; ++c) b[r * 3 + c] = row.x * a[c] + row.y * a[3 + c] + row.z * a[6 + c];
    }
    const V3 o = rot(p.marker_inv, sub(at, p.marker_at));
    // plane z = 0: (x, y) = (o.x d.z - o.z d.x, o.y d.z - o.z d.y) / d.z, in front when -o.z / d.z > 0
    Homography h;
    const double s = o.z > 0 ? -1 : 1;  // w = -d.z * sign keeps w > 0 for rays that meet the front
    for (int c = 0; c < 3; ++c) {
        const double ax = o.x * b[6 + c] - o.z * b[c], ay = o.y * b[6 + c] - o.z * b[3 + c], w = b[6 + c];
        // bitmap x = bx0 + (a + half) * per_x, bitmap y = by0 + (half - b) * per_y
        h.n[c] = s * (ax * p.per_x + (p.bx0 + p.half * p.per_x) * w);
        h.n[3 + c] = s * (-ay * p.per_y + (p.by0 + p.half * p.per_y) * w);
        h.n[6 + c] = s * w;
    }
    if (o.z <= 0) for (double& v : h.n) v = 0;  // the camera behind the print sees its back: nothing painted
    return h;
}

struct RideTrack {
    const RideOptions* o = nullptr;
    double yaw = 0, pitch = 0;
    V3 position(double s) const { return {0, D(o->height), -ride_distance(*o, s)}; }
    Q sensor(double s) const {
        const Q base = mul(axis_angle(0, 1, 0, -yaw), axis_angle(1, 0, 0, pitch));
        return mul(base, qd(shake_rotation(o->shake, s)));
    }
};

// A rigid transform in double: rotation then translation.
struct DPose {
    Q q{};
    V3 t{};
};
DPose dcompose(const DPose& a, const DPose& b) { return {mul(a.q, b.q), add(rot(a.q, b.t), a.t)}; }
DPose yaw_shift(double yaw, const V3& t) { return {axis_angle(0, 1, 0, yaw), t}; }
Pose pose_of(const DPose& p) { return {vf(p.t), qf(p.q)}; }

bool world_set(const RideWorld& w) {
    return w.drift.x != 0 || w.drift.y != 0 || w.drift.z != 0 || w.drift_yaw != 0 || !w.jumps.empty() || !w.lost.empty() || w.pose_noise_m > 0 || w.pose_noise_deg > 0 ||
           w.detection_noise_px > 0;
}

DPose alignment_at(const RideWorld& w, double t, bool known_only) {
    DPose e = known_only ? DPose{} : yaw_shift(D(w.drift_yaw) * kPi / 180 * t, {D(w.drift.x) * t, D(w.drift.y) * t, D(w.drift.z) * t});
    std::vector<const RideJump*> order;
    for (const RideJump& j : w.jumps) order.push_back(&j);
    std::stable_sort(order.begin(), order.end(), [](const RideJump* a, const RideJump* b) { return a->at < b->at; });
    for (const RideJump* j : order)
        if (D(j->at) <= t && (j->known || !known_only)) {
            DPose jump = yaw_shift(D(j->yaw) * kPi / 180, vd(j->offset));
            if (j->pitch != 0) {
                const Q tilt = axis_angle(1, 0, 0, D(j->pitch) * kPi / 180);
                jump = dcompose(jump, {tilt, sub(vd(j->pivot), rot(tilt, vd(j->pivot)))});
            }
            e = dcompose(jump, e);
        }
    return e;
}

// A deterministic normal-like number of unit spread: four uniforms of a hash summed (Irwin-Hall).
double noise_unit(std::uint64_t key) {
    double s = 0;
    for (std::uint64_t i = 0; i < 4; ++i) s += static_cast<double>(mix64(key * 4 + i) >> 11) / 9007199254740992.0 - 0.5;
    return s * 1.7320508075688772;
}

std::uint32_t samples_for(std::uint32_t asked, std::int64_t exposure_ns) {
    if (asked != 0) return asked;
    return static_cast<std::uint32_t>(std::clamp<std::int64_t>((exposure_ns + 999999) / 1000000, 1, 16));
}

// Paints one marker over the image: per pixel and exposure instant, a pixel whose corners fall in one bitmap cell takes it whole, else ss x ss samples.
void paint(std::vector<std::uint8_t>& image, const Intrinsics& k, const RideTrack& track, double centre_s, const RideOptions& o, const MarkerPlacement& m, const Painter& p) {
    const std::uint32_t w = k.width, h = k.height;
    const std::uint32_t nt = samples_for(o.time_samples, o.exposure_ns), ss = std::max(1u, o.supersample);
    const double exposure = static_cast<double>(o.exposure_ns) / 1e9, skew = static_cast<double>(o.rolling_shutter_ns) / 1e9;
    auto instant = [&](std::uint32_t s, double row) {
        return centre_s + exposure * ((static_cast<double>(s) + 0.5) / nt - 0.5) + skew * (h > 1 ? row / (h - 1) - 0.5 : 0);
    };
    // the whole bitmap's box (its white rim too) over the exposure and the rows' times; a corner behind the near plane leaves it unpainted
    const double bl = -p.bx0 / p.per_x - p.half, br = (static_cast<double>(p.bitmap->width) - p.bx0) / p.per_x - p.half;
    const double bt = p.half + p.by0 / p.per_y, bb = p.half - (static_cast<double>(p.bitmap->height) - p.by0) / p.per_y;
    const V3 local[4] = {{bl, bb, 0}, {br, bb, 0}, {br, bt, 0}, {bl, bt, 0}};
    double minx = 1e30, miny = 1e30, maxx = -1e30, maxy = -1e30;
    for (const double row : {0.0, static_cast<double>(h > 0 ? h - 1 : 0)})
        for (std::uint32_t s = 0; s < nt; ++s) {
            const double t = instant(s, row);
            const Q q = track.sensor(t);
            const V3 at = track.position(t);
            for (const V3& l : local) {
                const V3 c = rot(conj(q), sub(add(rot(qd(m.pose.rotation), l), vd(m.pose.position)), at));
                if (c.z > -kNear) return;
                double u = 0, v = 0;
                (void)project(k, c, u, v);
                minx = std::min(minx, u), maxx = std::max(maxx, u), miny = std::min(miny, v), maxy = std::max(maxy, v);
            }
        }
    const auto box = [](double v, std::uint32_t side) { return static_cast<std::int64_t>(std::clamp(v, 0.0, static_cast<double>(side))); };
    const std::int64_t x0 = box(std::floor(minx) - 2, w), x1 = box(std::ceil(maxx) + 3, w);
    const std::int64_t y0 = box(std::floor(miny) - 2, h), y1 = box(std::ceil(maxy) + 3, h);
    if (x0 >= x1 || y0 >= y1) return;
    const MarkerBitmap& b = *p.bitmap;
    const double bw = b.width, bh = b.height;
    std::vector<Homography> rows(nt);
    std::vector<std::uint32_t> sums(static_cast<std::size_t>(x1 - x0));
    for (std::int64_t y = y0; y < y1; ++y) {
        for (std::uint32_t s = 0; s < nt; ++s) {
            const double t = instant(s, static_cast<double>(y));
            rows[s] = homography(p, k, track.sensor(t), track.position(t));
        }
        std::fill(sums.begin(), sums.end(), 0u);
        for (std::int64_t x = x0; x < x1; ++x) {
            const std::uint32_t under = image[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)];
            std::uint32_t sum = 0;
            for (std::uint32_t s = 0; s < nt; ++s) {
                const Homography& hm = rows[s];
                const double xd = static_cast<double>(x), yd = static_cast<double>(y);
                const double us[4] = {xd - 0.5, xd + 0.5, xd - 0.5, xd + 0.5}, vs[4] = {yd - 0.5, yd - 0.5, yd + 0.5, yd + 0.5};
                double cx[4], cy[4];
                bool ok = true;
                for (int c = 0; c < 4; ++c) ok = hm.map(us[c], vs[c], cx[c], cy[c]) && ok;
                if (ok) {
                    const bool left = cx[0] < 0 && cx[1] < 0 && cx[2] < 0 && cx[3] < 0, right = cx[0] >= bw && cx[1] >= bw && cx[2] >= bw && cx[3] >= bw;
                    const bool above = cy[0] < 0 && cy[1] < 0 && cy[2] < 0 && cy[3] < 0, below = cy[0] >= bh && cy[1] >= bh && cy[2] >= bh && cy[3] >= bh;
                    if (left || right || above || below) {
                        sum += under * ss * ss;
                        continue;
                    }
                    const double fx0 = std::floor(cx[0]), fy0 = std::floor(cy[0]);
                    bool one = fx0 >= 0 && fy0 >= 0 && fx0 < bw && fy0 < bh;
                    for (int c = 1; c < 4 && one; ++c) one = std::floor(cx[c]) == fx0 && std::floor(cy[c]) == fy0;
                    if (one) {
                        sum += static_cast<std::uint32_t>(b.pixels[static_cast<std::size_t>(fy0) * b.width + static_cast<std::size_t>(fx0)]) * ss * ss;
                        continue;
                    }
                }
                for (std::uint32_t j = 0; j < ss; ++j)
                    for (std::uint32_t i = 0; i < ss; ++i) {
                        double bx = 0, by = 0;
                        const double u = xd - 0.5 + (i + 0.5) / ss, v = yd - 0.5 + (j + 0.5) / ss;
                        if (hm.map(u, v, bx, by) && bx >= 0 && by >= 0 && bx < bw && by < bh)
                            sum += b.pixels[static_cast<std::size_t>(by) * b.width + static_cast<std::size_t>(bx)];
                        else
                            sum += under;
                    }
            }
            sums[static_cast<std::size_t>(x - x0)] = sum;
        }
        const std::uint32_t n = nt * ss * ss;
        for (std::int64_t x = x0; x < x1; ++x) image[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)] = static_cast<std::uint8_t>((sums[static_cast<std::size_t>(x - x0)] + n / 2) / n);
    }
}

}  // namespace

MarkerBitmap marker_pattern(std::uint32_t id) {
    MarkerBitmap b;
    b.width = b.height = 10;
    b.pixels.assign(100, 255);
    const std::uint64_t bits = core::xxh64(&id, sizeof id, 0x5346415255ull);
    for (std::uint32_t y = 1; y < 9; ++y)
        for (std::uint32_t x = 1; x < 9; ++x) {
            const bool border = x == 1 || y == 1 || x == 8 || y == 8;
            const std::uint32_t bit = (y - 2) * 6 + (x - 2);
            b.pixels[y * 10 + x] = border || ((bits >> (bit % 64)) & 1) == 0 ? 0 : 255;
        }
    return b;
}

bool black_square(const MarkerBitmap& b, std::uint32_t& x0, std::uint32_t& y0, std::uint32_t& x1, std::uint32_t& y1) noexcept {
    x0 = b.width, y0 = b.height, x1 = 0, y1 = 0;
    if (b.pixels.size() < static_cast<std::size_t>(b.width) * b.height) return false;
    for (std::uint32_t y = 0; y < b.height; ++y)
        for (std::uint32_t x = 0; x < b.width; ++x)
            if (b.pixels[static_cast<std::size_t>(y) * b.width + x] < 128) x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x + 1), y1 = std::max(y1, y + 1);
    return x1 > x0 && y1 > y0;
}

bool marker_corners(const MarkerPlacement& m, const Pose& sensor, const Intrinsics& k, Vec2 (&out)[4]) noexcept {
    const double hs = static_cast<double>(m.size) / 2;
    const V3 local[4] = {{-hs, -hs, 0}, {hs, -hs, 0}, {hs, hs, 0}, {-hs, hs, 0}};
    for (int i = 0; i < 4; ++i) {
        const V3 world = add(rot(qd(m.pose.rotation), local[i]), vd(m.pose.position));
        const V3 c = rot(conj(qd(sensor.rotation)), sub(world, vd(sensor.position)));
        double u = 0, v = 0;
        if (!project(k, c, u, v)) return false;
        out[i] = {static_cast<float>(u), static_cast<float>(v)};
    }
    return true;
}

std::string marker_list_json(std::span<const MarkerPlacement> markers) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Array list;
    for (const MarkerPlacement& m : markers) {
        const Vec3 p = m.pose.position;
        const Quat q = m.pose.rotation;
        list.push_back(Value(Object{{"id", Value(static_cast<std::int64_t>(m.id))}, {"size", Value(static_cast<double>(m.size))},
                                    {"position", Value(Array{Value(static_cast<double>(p.x)), Value(static_cast<double>(p.y)), Value(static_cast<double>(p.z))})},
                                    {"rotation", Value(Array{Value(static_cast<double>(q.x)), Value(static_cast<double>(q.y)), Value(static_cast<double>(q.z)), Value(static_cast<double>(q.w))})}}));
    }
    return core::json::write(Value(Object{{"markers", Value(std::move(list))}}));
}

Status parse_marker_list(std::string_view json, std::vector<MarkerPlacement>& out, std::string& error) {
    out.clear();
    core::json::Value root;
    core::json::ParseError pe;
    if (!core::json::parse(json, root, pe)) { error = "marker list: " + pe.message; return Status::Corrupt; }
    const core::json::Value* list = root.type() == core::json::Type::Object ? root.find("markers") : nullptr;
    if (list == nullptr || list->type() != core::json::Type::Array) { error = "marker list: no markers array"; return Status::Corrupt; }
    for (const core::json::Value& v : list->as_array()) {
        const core::json::Value *id = v.find("id"), *size = v.find("size"), *pos = v.find("position"), *rot_v = v.find("rotation");
        // range-checked before the narrowing: a double beyond a float's range is undefined behaviour to convert
        auto numbers = [](const core::json::Value* a, std::size_t n, double limit, float* dst) {
            if (a == nullptr || a->type() != core::json::Type::Array || a->as_array().size() != n) return false;
            for (std::size_t i = 0; i < n; ++i) {
                const double v = a->as_array()[i].is_number() ? a->as_array()[i].as_double() : std::numeric_limits<double>::quiet_NaN();
                if (!(std::fabs(v) <= limit)) return false;
                dst[i] = static_cast<float>(v);
            }
            return true;
        };
        MarkerPlacement m;
        float p[3], q[4];
        const double edge = size != nullptr && size->is_number() ? size->as_double() : std::numeric_limits<double>::quiet_NaN();
        if (out.size() >= kMaxListedMarkers) {
            error = "marker list: more than " + std::to_string(kMaxListedMarkers) + " markers";
            return Status::Corrupt;
        }
        if (id == nullptr || !id->is_number() || id->as_int() < 0 || id->as_int() > 0xFFFFFFFF || !(edge >= kMinMarkerSize && edge <= kMaxMarkerSize) ||
            !numbers(pos, 3, kMaxCoordinate, p) || !numbers(rot_v, 4, 2, q)) {
            error = "marker list: entry " + std::to_string(out.size()) + " needs id, size from 1 mm to 100 m, position [x, y, z] within 1000 km and rotation [x, y, z, w]";
            return Status::Corrupt;
        }
        m.id = static_cast<std::uint32_t>(id->as_int());
        m.size = static_cast<float>(size->as_double());
        m.pose = {{p[0], p[1], p[2]}, {q[0], q[1], q[2], q[3]}};
        out.push_back(m);
    }
    return Status::Ok;
}

Shake default_shake() {
    Shake s;
    s.tones = {{2.3f, {0.006f, 0, 0}, 0.0f}, {7.9f, {0.003f, 0, 0}, 1.3f}, {14.5f, {0.0015f, 0, 0}, 2.1f},
               {3.1f, {0, 0, 0.004f}, 0.7f}, {5.3f, {0, 0.003f, 0}, 0.2f}, {21.0f, {0, 0.001f, 0.001f}, 2.9f}};
    return s;
}

Shake shake_from_gyro(std::span<const ImuSample> samples) {
    Shake out;
    out.tones.clear();
    std::vector<const ImuSample*> g;
    for (const ImuSample& s : samples)
        if (s.kind == ImuKind::Gyroscope && (g.empty() || s.timestamp_ns > g.back()->timestamp_ns)) g.push_back(&s);
    if (g.size() < 2) return out;
    const std::int64_t first = g.front()->timestamp_ns;
    V3 window{}, sum{};
    std::size_t lo = 0, hi = 0;
    out.track_ns.push_back(0);
    out.track.push_back({});
    for (std::size_t i = 0; i + 1 < g.size(); ++i) {
        const std::int64_t t = g[i]->timestamp_ns;
        while (hi < g.size() && g[hi]->timestamp_ns <= t + 500000000) window = add(window, vd(g[hi]->value)), ++hi;
        while (lo < hi && g[lo]->timestamp_ns < t - 500000000) window = sub(window, vd(g[lo]->value)), ++lo;
        const double n = static_cast<double>(hi - lo), dt = static_cast<double>(g[i + 1]->timestamp_ns - t) / 1e9;
        // the device's axes into the sensor camera's: v_sensor = turn v_device
        const V3 v = vd(g[i]->value);
        const V3 w = rot(kDisplayFromSensor, {v.x - window.x / n, v.y - window.y / n, v.z - window.z / n});
        sum = {sum.x + w.x * dt, sum.y + w.y * dt, sum.z + w.z * dt};
        out.track_ns.push_back(g[i + 1]->timestamp_ns - first);
        out.track.push_back(vf(sum));
    }
    return out;
}

Quat shake_rotation(const Shake& shake, double t) noexcept {
    V3 r{};
    if (shake.track_ns.size() >= 2 && shake.track_ns.size() == shake.track.size() && shake.track_ns.back() > 0) {
        const std::int64_t span = shake.track_ns.back();
        std::int64_t at = jage::core::saturate_cast<std::int64_t>(std::floor(t * 1e9));
        at %= span;
        if (at < 0) at += span;
        const std::size_t i = static_cast<std::size_t>(std::upper_bound(shake.track_ns.begin(), shake.track_ns.end(), at) - shake.track_ns.begin());
        const std::size_t b = std::min(i, shake.track_ns.size() - 1), a = b - 1;
        const double f = static_cast<double>(at - shake.track_ns[a]) / static_cast<double>(std::max<std::int64_t>(1, shake.track_ns[b] - shake.track_ns[a]));
        const V3 ra = vd(shake.track[a]), rb = vd(shake.track[b]);
        r = {ra.x + (rb.x - ra.x) * f, ra.y + (rb.y - ra.y) * f, ra.z + (rb.z - ra.z) * f};
    } else {
        for (const ShakeTone& tone : shake.tones) {
            const double a = core::detmath::sin(2 * kPi * static_cast<double>(tone.hz) * t + static_cast<double>(tone.phase));
            r = {r.x + a * static_cast<double>(tone.amplitude.x), r.y + a * static_cast<double>(tone.amplitude.y), r.z + a * static_cast<double>(tone.amplitude.z)};
        }
    }
    const double k = D(shake.scale);
    return qf(from_vector({r.x * k, r.y * k, r.z * k}));
}

std::vector<MarkerPlacement> default_ride_markers() {
    std::vector<MarkerPlacement> out;
    const double turn = 30 * kPi / 180;
    const double ahead[3] = {15, 35, 60}, right[3] = {3.0, 3.5, 4.0}, up[3] = {1.2, 1.4, 1.3};
    std::uint32_t id = 0;
    for (int s = 0; s < 3; ++s)
        for (int side = 0; side < 2; ++side) {
            // facing the oncoming vehicle (+z) turned towards the track (-x)
            const Q q = axis_angle(0, 1, 0, -turn);
            const V3 along = rot(q, {1, 0, 0});
            const double off = side == 0 ? -0.25 : 0.25;
            out.push_back({id++, 0.15f, {vf({right[s] + along.x * off, up[s], -ahead[s] + along.z * off}), qf(q)}});
        }
    return out;
}

double ride_distance(const RideOptions& o, double t) noexcept {
    const std::size_t n = o.travel.size() / 2;
    if (n == 0) return D(o.speed) * t;
    if (t <= D(o.travel[0])) return D(o.travel[1]);
    for (std::size_t i = 1; i < n; ++i) {
        const double t0 = D(o.travel[2 * i - 2]), t1 = D(o.travel[2 * i]);
        if (t > t1) continue;
        const double a = t1 > t0 ? (t - t0) / (t1 - t0) : 1;
        return D(o.travel[2 * i - 1]) + a * (D(o.travel[2 * i + 1]) - D(o.travel[2 * i - 1]));
    }
    return D(o.travel[2 * n - 1]);
}

std::vector<MarkerPlacement> route_markers(std::uint32_t count, float spacing, float first) {
    std::vector<MarkerPlacement> out;
    const Q q = axis_angle(0, 1, 0, -30 * kPi / 180);
    const V3 along = rot(q, {1, 0, 0});
    for (std::uint32_t id = 0; id < count; ++id) {
        const std::uint32_t s = id / 2;
        const double ahead = D(first) + D(spacing) * s, right = 3.0 + 0.5 * (s % 3), up = 1.2 + 0.1 * (s % 3), off = id % 2 == 0 ? -0.25 : 0.25;
        out.push_back({id, 0.15f, {vf({right + along.x * off, up, -ahead + along.z * off}), qf(q)}});
    }
    return out;
}

Recording synthesize_ride(const RideOptions& o) {
    Recording r;
    r.version = kRecordingVersion;
    const std::uint32_t fps = std::max(1u, o.fps);
    r.camera = {o.image_width, o.image_height, o.view_height, o.view_width, fps, fps, Facing::Back};
    r.view_width = o.view_width;
    r.view_height = o.view_height;
    r.images = o.images ? CaptureImages::Full : CaptureImages::None;
    const float f = o.focal * static_cast<float>(o.image_width);
    const Intrinsics k{f, f, (static_cast<float>(o.image_width) - 1) / 2, (static_cast<float>(o.image_height) - 1) / 2, o.image_width, o.image_height};
    Vec2 uv[4];
    background_uvs(0, o.view_width, o.view_height, o.image_width, o.image_height, Facing::Back, uv);
    Lens lens;
    if (!lens_from_corners(k, uv, lens)) lens = {};
    const std::vector<MarkerPlacement> markers = o.markers.empty() ? default_ride_markers() : o.markers;
    std::vector<MarkerBitmap> own(markers.size());
    std::vector<Painter> painters(markers.size());
    for (std::size_t i = 0; i < markers.size(); ++i) {
        const MarkerBitmap* b = i < o.bitmaps.size() && !o.bitmaps[i].pixels.empty() ? &o.bitmaps[i] : nullptr;
        if (b == nullptr) {
            own[i] = marker_pattern(markers[i].id);
            b = &own[i];
        }
        std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        Painter& p = painters[i];
        p.bitmap = b;
        if (!black_square(*b, x0, y0, x1, y1)) { p.bitmap = nullptr; continue; }
        p.bx0 = x0, p.by0 = y0;
        p.per_x = (x1 - x0) / static_cast<double>(markers[i].size);
        p.per_y = (y1 - y0) / static_cast<double>(markers[i].size);
        p.half = static_cast<double>(markers[i].size) / 2;
        p.marker_inv = conj(qd(markers[i].pose.rotation));
        p.marker_at = vd(markers[i].pose.position);
    }
    RideTrack track{&o, static_cast<double>(o.yaw) * kPi / 180, static_cast<double>(o.pitch) * kPi / 180};
    const std::int64_t interval = 1000000000 / static_cast<std::int64_t>(fps);
    const std::size_t pixels = static_cast<std::size_t>(o.image_width) * o.image_height;
    const bool world = world_set(o.world);
    for (std::uint32_t n = 0; n < o.frames; ++n) {
        RecordedFrame rf;
        Frame& fr = rf.frame;
        fr.index = n + 1;
        fr.timestamp_ns = 1000000000 + static_cast<std::int64_t>(n) * interval;
        const double s = static_cast<double>(n) / fps;
        const Q sensor = track.sensor(s);
        const V3 at = track.position(s);
        fr.tracking = TrackingState::Tracking;
        DPose seen{sensor, at};
        if (world) {
            seen = dcompose(alignment_at(o.world, s, false), seen);
            const double rn = D(o.world.pose_noise_deg) * kPi / 180, tn = D(o.world.pose_noise_m);
            const std::uint64_t key = static_cast<std::uint64_t>(n) << 8;
            if (rn > 0) seen.q = mul(seen.q, from_vector({rn * noise_unit(key + 1), rn * noise_unit(key + 2), rn * noise_unit(key + 3)}));
            if (tn > 0) seen.t = add(seen.t, {tn * noise_unit(key + 4), tn * noise_unit(key + 5), tn * noise_unit(key + 6)});
            bool anchor_paused = false;
            for (const RideLoss& l : o.world.lost) {
                if (s >= D(l.from) && s < D(l.to)) fr.tracking = TrackingState::Paused, fr.failure = TrackingFailure::ExcessiveMotion;
                anchor_paused = anchor_paused || (s >= D(l.from) && s < std::max(D(l.to), D(l.anchors_to)));
            }
            const bool anchor_tracks = fr.tracking == TrackingState::Tracking && !anchor_paused;
            rf.anchors.push_back({1, pose_of(alignment_at(o.world, s, true)), anchor_tracks ? TrackingState::Tracking : TrackingState::Paused, 0});
        }
        const Pose truth{vf(at), qf(sensor)};
        fr.camera = {vf(seen.t), qf(mul(seen.q, kDisplayFromSensor))};
        fr.sensor.present = kSensorPose | kSensorExposure | kSensorSkew;
        fr.sensor.physical = {vf(seen.t), qf(seen.q)};
        fr.sensor.exposure_ns = o.exposure_ns;
        fr.sensor.rolling_shutter_skew_ns = o.rolling_shutter_ns;
        fr.lens = lens;
        fr.intrinsics = k;
        fr.light = {true, 0.6f, {1, 1, 1}};
        fr.thermal = {ThermalStatus::None, 0.3f};
        fr.view_width = o.view_width;
        fr.view_height = o.view_height;
        if (o.images) {
            rf.image_width = o.image_width;
            rf.image_height = o.image_height;
            rf.luminance.assign(pixels, o.background);
            // far markers first, so a nearer one paints over
            std::vector<std::size_t> order(markers.size());
            for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
            auto distance = [&](std::size_t i) { const V3 d = sub(vd(markers[i].pose.position), at); return d.x * d.x + d.y * d.y + d.z * d.z; };
            std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return distance(a) > distance(b); });
            for (const std::size_t i : order)
                if (painters[i].bitmap != nullptr) paint(rf.luminance, k, track, s, o, markers[i], painters[i]);
            if (o.noise > 0) {
                const std::uint32_t span = 2u * o.noise + 1;
                for (std::size_t i = 0; i < pixels; ++i) {
                    const int v = static_cast<int>(rf.luminance[i]) + static_cast<int>(mix64((static_cast<std::uint64_t>(n) << 32) ^ i) % span) - o.noise;
                    rf.luminance[i] = static_cast<std::uint8_t>(std::clamp(v, 0, 255));
                }
            }
        }
        if (o.truth_detections > 0)
            for (const MarkerPlacement& m : markers) {
                Detection d;
                // the print faces the camera and every corner lies inside the image
                const V3 local = rot(conj(qd(m.pose.rotation)), sub(at, vd(m.pose.position)));
                if (local.z <= 0 || !marker_corners(m, truth, k, d.corners)) continue;
                if (o.rolling_shutter_ns > 0 && o.image_height > 1) {
                    // each corner where its own row was exposed: the row's time from the corner, twice
                    const double skew = static_cast<double>(o.rolling_shutter_ns) / 1e9, hs = D(m.size) / 2;
                    const V3 corner[4] = {{-hs, -hs, 0}, {hs, -hs, 0}, {hs, hs, 0}, {-hs, hs, 0}};
                    for (int c = 0; c < 4; ++c)
                        for (int pass = 0; pass < 2; ++pass) {
                            const double t = s + skew * (D(d.corners[c].y) / (o.image_height - 1) - 0.5);
                            const V3 world_point = add(rot(qd(m.pose.rotation), corner[c]), vd(m.pose.position));
                            double u = 0, v = 0;
                            if (project(k, rot(conj(track.sensor(t)), sub(world_point, track.position(t))), u, v)) d.corners[c] = {static_cast<float>(u), static_cast<float>(v)};
                        }
                }
                if (o.world.detection_noise_px > 0) {
                    const double px = D(o.world.detection_noise_px);
                    const std::uint64_t key = (static_cast<std::uint64_t>(n) << 24) ^ (static_cast<std::uint64_t>(m.id) << 4) ^ 0x5A5A000000000000ull;
                    for (std::uint64_t c = 0; c < 4; ++c)
                        d.corners[c] = {static_cast<float>(D(d.corners[c].x) + px * noise_unit(key + 2 * c)), static_cast<float>(D(d.corners[c].y) + px * noise_unit(key + 2 * c + 1))};
                }
                double edge = 1e30;
                bool inside = true;
                for (int i = 0; i < 4; ++i) {
                    const Vec2 a = d.corners[i], b = d.corners[(i + 1) % 4];
                    edge = std::min(edge, core::detmath::hypot(D(b.x) - D(a.x), D(b.y) - D(a.y)));
                    inside = inside && a.x >= 0 && a.y >= 0 && a.x <= static_cast<float>(o.image_width - 1) && a.y <= static_cast<float>(o.image_height - 1);
                }
                if (!inside || edge < D(o.truth_detections)) continue;
                d.frame_timestamp_ns = fr.timestamp_ns;
                d.id = m.id;
                d.margin = static_cast<float>(edge);
                rf.detections.push_back(d);
            }
        r.frames.push_back(std::move(rf));
    }
    if (o.imu_hz > 0 && !r.frames.empty()) {
        // the samples in the device's axes (the display camera's), gravity only: the vehicle keeps its speed
        const std::int64_t period = 1000000000 / static_cast<std::int64_t>(o.imu_hz);
        const std::int64_t first = r.frames.front().frame.timestamp_ns, end = r.frames.back().frame.timestamp_ns + interval;
        auto display = [&](double s) { return mul(track.sensor(s), kDisplayFromSensor); };
        std::size_t gap = 0;
        for (std::int64_t t = first; t < end; t += period) {
            while (gap + 1 < r.frames.size() && r.frames[gap + 1].frame.timestamp_ns <= t) ++gap;
            const double s = static_cast<double>(t - first) / 1e9;
            const V3 gyro = body_rate(display, s);
            const V3 accel = rot(conj(display(s)), {0, kGravity, 0});
            r.frames[gap].imu.push_back({ImuKind::Accelerometer, t, vf(accel)});
            r.frames[gap].imu.push_back({ImuKind::Gyroscope, t, vf(gyro)});
        }
    }
    return r;
}

Pose ride_alignment(const RideWorld& world, double t) noexcept { return pose_of(alignment_at(world, t, false)); }
Pose ride_known_correction(const RideWorld& world, double t) noexcept { return pose_of(alignment_at(world, t, true)); }

const Pose* RideTruth::at(std::int64_t timestamp_ns) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = std::lower_bound(timestamps_ns.begin(), timestamps_ns.end(), timestamp_ns);
    return it != timestamps_ns.end() && *it == timestamp_ns ? &alignment[static_cast<std::size_t>(it - timestamps_ns.begin())] : nullptr;
}

std::string ride_truth_json(const RideOptions& o, const Recording& ride) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    std::vector<MarkerPlacement> markers = o.markers.empty() ? default_ride_markers() : o.markers;
    core::json::Value root;
    core::json::ParseError pe;
    (void)core::json::parse(marker_list_json(markers), root, pe);
    Array frames;
    const std::int64_t first = ride.frames.empty() ? 0 : ride.frames.front().frame.timestamp_ns;
    const bool tilted = std::any_of(o.world.jumps.begin(), o.world.jumps.end(), [](const RideJump& j) { return j.pitch != 0; });
    for (const RecordedFrame& rf : ride.frames) {
        const DPose e = alignment_at(o.world, static_cast<double>(rf.frame.timestamp_ns - first) / 1e9, false);
        if (tilted) {
            frames.push_back(Value(Object{{"t", Value(rf.frame.timestamp_ns)}, {"pose", Value(Array{Value(e.t.x), Value(e.t.y), Value(e.t.z), Value(e.q.x), Value(e.q.y), Value(e.q.z), Value(e.q.w)})}}));
            continue;
        }
        // the alignment is a turn about +y: its yaw is 2 atan2(q.y, q.w)
        const double yaw = 2 * core::detmath::atan2(e.q.y, e.q.w);
        frames.push_back(Value(Object{{"t", Value(rf.frame.timestamp_ns)}, {"alignment", Value(Array{Value(yaw), Value(e.t.x), Value(e.t.y), Value(e.t.z)})}}));
    }
    root.as_object().emplace_back("frames", Value(std::move(frames)));
    return core::json::write(root);
}

Status parse_ride_truth(std::string_view json, RideTruth& out, std::string& error) {
    out = {};
    if (parse_marker_list(json, out.markers, error) != Status::Ok) return Status::Corrupt;
    core::json::Value root;
    core::json::ParseError pe;
    (void)core::json::parse(json, root, pe);
    const core::json::Value* frames = root.find("frames");
    if (frames == nullptr || frames->type() != core::json::Type::Array) { error = "ride truth: no frames array"; return Status::Corrupt; }
    for (const core::json::Value& f : frames->as_array()) {
        const core::json::Value *t = f.find("t"), *a = f.find("alignment"), *full = f.find("pose");
        const bool tilted = a == nullptr && full != nullptr;
        const std::size_t n = tilted ? 7 : 4;
        if (tilted) a = full;
        if (t == nullptr || !t->is_number() || a == nullptr || a->type() != core::json::Type::Array || a->as_array().size() != n) {
            error = "ride truth: a frame needs t and alignment [yaw, x, y, z] or pose [x, y, z, qx, qy, qz, qw]";
            return Status::Corrupt;
        }
        double v[7];
        for (std::size_t i = 0; i < n; ++i) {
            v[i] = a->as_array()[i].is_number() ? a->as_array()[i].as_double() : std::numeric_limits<double>::quiet_NaN();
            if (!(std::fabs(v[i]) <= kMaxCoordinate)) { error = "ride truth: an alignment value is not a number within 1000 km"; return Status::Corrupt; }
        }
        if (!(t->as_double() >= 0 && t->as_double() <= 9.2e18)) { error = "ride truth: a frame time is not a timestamp"; return Status::Corrupt; }
        if (tilted && !(std::fabs(std::sqrt(v[3] * v[3] + v[4] * v[4] + v[5] * v[5] + v[6] * v[6]) - 1) < 1e-3)) { error = "ride truth: a pose's rotation is not a unit quaternion"; return Status::Corrupt; }
        const std::int64_t ts = t->as_int();
        if (!out.timestamps_ns.empty() && ts <= out.timestamps_ns.back()) { error = "ride truth: frame times must increase"; return Status::Corrupt; }
        out.timestamps_ns.push_back(ts);
        out.alignment.push_back(tilted ? pose_of(DPose{Q{v[3], v[4], v[5], v[6]}, V3{v[0], v[1], v[2]}}) : pose_of(yaw_shift(v[0], {v[1], v[2], v[3]})));
    }
    return Status::Ok;
}

Status add_shake(Recording& rec, const AddShakeOptions& o, std::string& error) {
    if (rec.frames.empty()) { error = "add shake: the recording has no frames"; return Status::InvalidArgument; }
    const std::int64_t first = rec.frames.front().frame.timestamp_ns;
    // the sensor-to-display turn of the recording, from its first frame with both poses
    Q display_from_sensor = kDisplayFromSensor;
    for (const RecordedFrame& rf : rec.frames)
        if ((rf.frame.sensor.present & kSensorPose) != 0) {
            display_from_sensor = mul(conj(qd(rf.frame.sensor.physical.rotation)), qd(rf.frame.camera.rotation));
            break;
        }
    auto shake_at = [&](double s) { return qd(shake_rotation(o.shake, s)); };
    // motion samples on a clock offset from the frames' get the shake of the frame time they were taken at
    std::int64_t imu_offset = 0;
    {
        std::vector<PoseSample> poses;
        std::vector<ImuSample> imu;
        for (const RecordedFrame& rf : rec.frames) {
            const bool physical = (rf.frame.sensor.present & kSensorPose) != 0;
            poses.push_back({rf.frame.timestamp_ns, physical ? rf.frame.sensor.physical.rotation : rf.frame.camera.rotation, rf.frame.tracking == TrackingState::Tracking});
            imu.insert(imu.end(), rf.imu.begin(), rf.imu.end());
        }
        const TimeOffset found = imu_time_offset(poses, imu);
        if (found.found) imu_offset = jage::core::saturate_cast<std::int64_t>(std::round(found.offset_ms * 1e6));
    }
    std::map<std::int64_t, std::pair<Q, std::size_t>> by_frame;
    for (RecordedFrame& rf : rec.frames) {
        Frame& f = rf.frame;
        const double s = static_cast<double>(f.timestamp_ns - first) / 1e9;
        const Q shake = shake_at(s);
        by_frame[f.timestamp_ns] = {shake, static_cast<std::size_t>(&rf - rec.frames.data())};
        const Q sensor = (f.sensor.present & kSensorPose) != 0 ? qd(f.sensor.physical.rotation) : mul(qd(f.camera.rotation), conj(display_from_sensor));
        const Q shaken = mul(sensor, shake);
        if ((f.sensor.present & kSensorPose) != 0) f.sensor.physical.rotation = qf(shaken);
        f.camera.rotation = qf(mul(shaken, display_from_sensor));
        if (rf.image_width == 0 || rf.image_height == 0 || rf.luminance.empty()) continue;
        const Intrinsics k = scaled_intrinsics(f.intrinsics, rf.image_width, rf.image_height);
        if (!(k.fx > 0) || !(k.fy > 0)) { error = "add shake: a frame with an image has no intrinsics"; return Status::InvalidArgument; }
        const std::uint32_t nt = o.blur ? samples_for(o.time_samples, (f.sensor.present & kSensorExposure) != 0 ? f.sensor.exposure_ns : 0) : 1;
        const double exposure = (f.sensor.present & kSensorExposure) != 0 ? static_cast<double>(f.sensor.exposure_ns) / 1e9 : 0;
        std::vector<Q> instants(nt);
        // the source direction of an output pixel: the new camera's ray turned back by the shake relative to the frame's centre instant
        for (std::uint32_t i = 0; i < nt; ++i) instants[i] = o.blur && nt > 1 ? shake_at(s + exposure * ((i + 0.5) / nt - 0.5)) : shake;
        const std::vector<std::uint8_t> src = rf.luminance;
        const std::uint32_t w = rf.image_width, h = rf.image_height;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                double sum = 0;
                for (const Q& q : instants) {
                    double u = 0, v = 0;
                    if (!project(k, rot(q, ray(k, x, y)), u, v)) u = x, v = y;
                    const double fx0 = std::floor(u), fy0 = std::floor(v), ax = u - fx0, ay = v - fy0;
                    auto at = [&](double xx, double yy) {
                        const std::int64_t xi = std::clamp<std::int64_t>(static_cast<std::int64_t>(xx), 0, w - 1), yi = std::clamp<std::int64_t>(static_cast<std::int64_t>(yy), 0, h - 1);
                        return static_cast<double>(src[static_cast<std::size_t>(yi) * w + static_cast<std::size_t>(xi)]);
                    };
                    const double clampx0 = std::clamp(fx0, -1.0, static_cast<double>(w)), clampy0 = std::clamp(fy0, -1.0, static_cast<double>(h));
                    sum += (at(clampx0, clampy0) * (1 - ax) + at(clampx0 + 1, clampy0) * ax) * (1 - ay) + (at(clampx0, clampy0 + 1) * (1 - ax) + at(clampx0 + 1, clampy0 + 1) * ax) * ay;
                }
                rf.luminance[static_cast<std::size_t>(y) * w + x] = static_cast<std::uint8_t>(std::clamp(std::floor(sum / nt + 0.5), 0.0, 255.0));
            }
    }
    // detections move with their frame's image; motion samples get the shake's rate and gravity's turn
    for (RecordedFrame& rf : rec.frames) {
        for (Detection& d : rf.detections) {
            const auto it = by_frame.find(d.frame_timestamp_ns);
            if (it == by_frame.end()) continue;
            const RecordedFrame* owner = &rec.frames[it->second.second];
            const std::uint32_t iw = owner->image_width != 0 ? owner->image_width : owner->frame.intrinsics.width, ih = owner->image_height != 0 ? owner->image_height : owner->frame.intrinsics.height;
            const Intrinsics k = scaled_intrinsics(owner->frame.intrinsics, iw, ih);
            for (Vec2& c : d.corners) {
                double u = 0, v = 0;
                if (project(k, rot(conj(it->second.first), ray(k, D(c.x), D(c.y))), u, v)) c = {static_cast<float>(u), static_cast<float>(v)};
            }
        }
        for (ImuSample& m : rf.imu) {
            const double s = static_cast<double>(m.timestamp_ns - imu_offset - first) / 1e9;
            const Q shake = shake_at(s);
            // in the device's axes: v_device = turn v_sensor; a turned body sees gravity and its old rate turned back, plus the shake's own rate
            const Q to_device = conj(display_from_sensor);
            const Q back = mul(mul(to_device, conj(shake)), conj(to_device));
            V3 v = rot(back, vd(m.value));
            if (m.kind == ImuKind::Gyroscope) {
                const V3 rate = rot(to_device, body_rate(shake_at, s));
                v = {v.x + rate.x, v.y + rate.y, v.z + rate.z};
            }
            m.value = vf(v);
        }
    }
    return Status::Ok;
}

}  // namespace jage::ar
