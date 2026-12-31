// Marker map and localisation: the 4-DoF alignment solve, the ambiguity rule, anchors per marker and the replay runner (manual 40).
#include "jage/ar/route.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <cmath>
#include <map>
#include <optional>

#include "jage/ar/recording.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kHuber = 2.0;          // pixels at 1080 lines: residuals above weigh linearly
constexpr std::uint32_t kScanSteps = 180;
constexpr std::size_t kRing = 64;        // frames whose pose a late observation may still name
constexpr std::int64_t kWindowNs = 1000000000;
constexpr double kPriorPx = 0.5;         // the corner noise a yaw prior is weighed against, pixels at 1080 lines

double D(float v) { return static_cast<double>(v); }

struct Corner {
    double X[3];       // the corner in the route frame
    double rt[9];      // the sensor's rotation transposed, row-major: camera = rt (world - c)
    double c[3];
    double fx, fy, cx, cy;
    double u, v;       // observed
    double scale;      // to pixels of a 1080-line image
    double w = 1;      // the sighting's weight from its marker's map uncertainty
};

void rotation_rows(Quat q, double (&r)[9]) {
    const double x = D(q.x), y = D(q.y), z = D(q.z), w = D(q.w);
    // R row-major, then transposed into rt
    const double m[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), 2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
                         2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i * 3 + j] = m[j * 3 + i];
}

// A map marker's position and yaw uncertainty seen as corner noise: the marker's apparent edge in pixels times its uncertainty in metres per metre of edge.
double map_noise_px(const Sighting& s, double scale) {
    double edge = 0;
    for (int i = 0; i < 4; ++i) edge += core::detmath::hypot(D(s.corners[(i + 1) % 4].x) - D(s.corners[i].x), D(s.corners[(i + 1) % 4].y) - D(s.corners[i].y)) / 4;
    const double metres = D(s.marker.sigma_position) + D(s.marker.size) / 2 * D(s.marker.sigma_yaw) * kPi / 180;
    return s.marker.size > 0 ? scale * edge * metres / D(s.marker.size) : 0;
}

// Each sighting weighs (s_best / s)^2 with s^2 = 0.5^2 + its map noise^2: the best known marker of the solve weighs 1.
void corners_of(std::span<const Sighting> sightings, std::vector<Corner>& out) {
    out.clear();
    double best = 0;
    for (const Sighting& s : sightings) {
        const std::uint32_t side = std::min(s.intrinsics.width, s.intrinsics.height);
        const double n = map_noise_px(s, side > 0 ? 1080.0 / static_cast<double>(side) : 1), var = kPriorPx * kPriorPx + n * n;
        best = best == 0 ? var : std::min(best, var);
    }
    for (const Sighting& s : sightings) {
        const double h = D(s.marker.size) / 2;
        const double local[4][2] = {{-h, -h}, {h, -h}, {h, h}, {-h, h}};
        double mr[9];
        rotation_rows(s.marker.pose.rotation, mr);  // transposed: mr is M^T
        Corner base{};
        rotation_rows(s.sensor.rotation, base.rt);
        base.c[0] = D(s.sensor.position.x), base.c[1] = D(s.sensor.position.y), base.c[2] = D(s.sensor.position.z);
        base.fx = D(s.intrinsics.fx), base.fy = D(s.intrinsics.fy), base.cx = D(s.intrinsics.cx), base.cy = D(s.intrinsics.cy);
        const std::uint32_t side = std::min(s.intrinsics.width, s.intrinsics.height);
        base.scale = side > 0 ? 1080.0 / static_cast<double>(side) : 1;
        const double n = map_noise_px(s, base.scale);
        base.w = best / (kPriorPx * kPriorPx + n * n);
        for (int i = 0; i < 4; ++i) {
            Corner c = base;
            for (int r = 0; r < 3; ++r) c.X[r] = mr[0 * 3 + r] * local[i][0] + mr[1 * 3 + r] * local[i][1];  // M (lx, ly, 0)
            c.X[0] += D(s.marker.pose.position.x), c.X[1] += D(s.marker.pose.position.y), c.X[2] += D(s.marker.pose.position.z);
            c.u = D(s.corners[i].x), c.v = D(s.corners[i].y);
            out.push_back(c);
        }
    }
}

// Residuals (2 per corner, scaled) and, with J, their derivatives by yaw and the shift; false for a corner behind the camera.
bool residual(const Corner& c, const double (&p)[4], double cs, double sn, double (&r)[2], double (*J)[4]) {
    const double P[3] = {cs * c.X[0] + sn * c.X[2] + p[1], c.X[1] + p[2], -sn * c.X[0] + cs * c.X[2] + p[3]};
    const double d[3] = {P[0] - c.c[0], P[1] - c.c[1], P[2] - c.c[2]};
    const double q[3] = {c.rt[0] * d[0] + c.rt[1] * d[1] + c.rt[2] * d[2], c.rt[3] * d[0] + c.rt[4] * d[1] + c.rt[5] * d[2], c.rt[6] * d[0] + c.rt[7] * d[1] + c.rt[8] * d[2]};
    const double w = -q[2];
    if (!(w > 1e-4)) return false;
    r[0] = c.scale * (c.cx + c.fx * q[0] / w - c.u);
    r[1] = c.scale * (c.cy - c.fy * q[1] / w - c.v);
    if (J == nullptr) return true;
    // dP/dyaw = (P.z - tz, 0, -(P.x - tx))
    const double dP[3] = {-sn * c.X[0] + cs * c.X[2], 0, -cs * c.X[0] - sn * c.X[2]};
    const double du[3] = {c.scale * c.fx / w, 0, c.scale * c.fx * q[0] / (w * w)};
    const double dv[3] = {0, -c.scale * c.fy / w, -c.scale * c.fy * q[1] / (w * w)};
    double dq[4][3];
    for (int k = 0; k < 3; ++k) dq[0][k] = c.rt[k * 3 + 0] * dP[0] + c.rt[k * 3 + 1] * dP[1] + c.rt[k * 3 + 2] * dP[2];
    for (int a = 0; a < 3; ++a)
        for (int k = 0; k < 3; ++k) dq[1 + a][k] = c.rt[k * 3 + a];
    for (int a = 0; a < 4; ++a) {
        J[0][a] = du[0] * dq[a][0] + du[1] * dq[a][1] + du[2] * dq[a][2];
        J[1][a] = dv[0] * dq[a][0] + dv[1] * dq[a][1] + dv[2] * dq[a][2];
    }
    return true;
}

constexpr double kBehind = 1e8;  // a corner behind the camera costs this much

// The corners' squared error; robust: weighted and Huber's (2 k |r| - k^2 beyond k), the cost the solve descends.
double cost(const std::vector<Corner>& cs, const double (&p)[4], bool robust = false) {
    double s = 0, c = 0, sn = 0;
    core::detmath::sincos(p[0], sn, c);
    for (const Corner& k : cs) {
        double r[2];
        if (!residual(k, p, c, sn, r, nullptr)) { s += kBehind; continue; }
        if (!robust) { s += r[0] * r[0] + r[1] * r[1]; continue; }
        for (const double e : r) s += k.w * (std::fabs(e) <= kHuber ? e * e : 2 * kHuber * std::fabs(e) - kHuber * kHuber);
    }
    return s;
}

// Gaussian elimination with partial pivoting; false when singular.
template <int N> bool solve(double (&a)[N][N], double (&b)[N], double (&x)[N]) {
    for (int i = 0; i < N; ++i) {
        int piv = i;
        for (int r = i + 1; r < N; ++r)
            if (std::fabs(a[r][i]) > std::fabs(a[piv][i])) piv = r;
        if (!(std::fabs(a[piv][i]) > 1e-300)) return false;
        if (piv != i) {
            for (int k = 0; k < N; ++k) std::swap(a[i][k], a[piv][k]);
            std::swap(b[i], b[piv]);
        }
        for (int r = i + 1; r < N; ++r) {
            const double f = a[r][i] / a[i][i];
            for (int k = i; k < N; ++k) a[r][k] -= f * a[i][k];
            b[r] -= f * b[i];
        }
    }
    for (int i = N - 1; i >= 0; --i) {
        double s = b[i];
        for (int k = i + 1; k < N; ++k) s -= a[i][k] * x[k];
        x[i] = s / a[i][i];
    }
    return true;
}

double wrap(double a) {
    const double r = std::remainder(a, 2 * kPi);
    return r <= -kPi ? r + 2 * kPi : r;
}

// The Huber-weighted normal matrix and gradient at p.
void normal(const std::vector<Corner>& cs, const double (&p)[4], double (&H)[4][4], double (&g)[4]) {
    for (int a = 0; a < 4; ++a) {
        g[a] = 0;
        for (int b = 0; b < 4; ++b) H[a][b] = 0;
    }
    double cs_ = 0, sn = 0;
    core::detmath::sincos(p[0], sn, cs_);
    for (const Corner& k : cs) {
        double r[2], J[2][4];
        if (!residual(k, p, cs_, sn, r, J)) continue;
        for (int e = 0; e < 2; ++e) {
            const double ar = std::fabs(r[e]);
            const double wgt = k.w * (ar <= kHuber ? 1 : kHuber / ar);
            for (int a = 0; a < 4; ++a) {
                g[a] += wgt * J[e][a] * r[e];
                for (int b = 0; b < 4; ++b) H[a][b] += wgt * J[e][a] * J[e][b];
            }
        }
    }
}

// prior_weight > 0: the start's yaw is a prior, a residual of prior_weight pixels per radian beside the corners
AlignmentFit refine(const std::vector<Corner>& cs, const Alignment& start, std::uint32_t max_iterations, double prior_weight = 0) {
    AlignmentFit fit;
    double p[4] = {start.yaw, start.x, start.y, start.z};
    auto total = [&](const double (&q)[4]) {
        const double d = prior_weight * wrap(q[0] - start.yaw);
        return cost(cs, q, true) + d * d;
    };
    double current = total(p);
    double lambda = 1e-3;
    std::uint32_t it = 0;
    bool converged = false;
    while (it < max_iterations && !converged) {
        ++it;
        double H[4][4], g[4];
        normal(cs, p, H, g);
        H[0][0] += prior_weight * prior_weight;
        g[0] += prior_weight * prior_weight * wrap(p[0] - start.yaw);
        bool improved = false;
        for (int attempt = 0; attempt < 8 && !improved; ++attempt) {
            double A[4][4], b[4], dx[4];
            for (int a = 0; a < 4; ++a) {
                for (int c = 0; c < 4; ++c) A[a][c] = H[a][c];
                A[a][a] += lambda * (H[a][a] + 1e-9);
                b[a] = -g[a];
            }
            if (!solve<4>(A, b, dx)) { lambda *= 10; continue; }
            const double next[4] = {wrap(p[0] + dx[0]), p[1] + dx[1], p[2] + dx[2], p[3] + dx[3]};
            const double c = total(next);
            if (c < current) {
                const double step = std::fabs(dx[0]) + std::fabs(dx[1]) + std::fabs(dx[2]) + std::fabs(dx[3]);
                for (int a = 0; a < 4; ++a) p[a] = next[a];
                current = c;
                lambda = std::max(1e-9, lambda / 10);
                improved = true;
                converged = step < 1e-9;
            } else {
                lambda *= 10;
            }
        }
        if (!improved) break;
    }
    fit.alignment = {p[0], p[1], p[2], p[3]};
    current = cost(cs, p);
    fit.sse = current;
    fit.iterations = it;
    fit.rms_px = cs.empty() ? 0 : std::sqrt(current / static_cast<double>(2 * cs.size()));
    fit.ok = !cs.empty() && current < kBehind;
    // the yaw's variance: the first diagonal element of the inverse normal matrix times the pixel variance
    double H[4][4], g[4], e0[4] = {1, 0, 0, 0}, col[4];
    normal(cs, p, H, g);
    H[0][0] += prior_weight * prior_weight;
    const double px = std::max(fit.rms_px, 0.3);
    fit.yaw_sigma = solve<4>(H, e0, col) && col[0] > 0 ? px * std::sqrt(col[0]) : kPi;
    return fit;
}

// The shift that best explains the rays at a fixed yaw: two linear equations per corner.
bool shift_at(const std::vector<Corner>& cs, double yaw, double (&t)[3]) {
    double A[3][3]{}, b[3]{};
    double c = 0, s = 0;
    core::detmath::sincos(yaw, s, c);
    for (const Corner& k : cs) {
        const double P0[3] = {c * k.X[0] + s * k.X[2], k.X[1], -s * k.X[0] + c * k.X[2]};
        const double d[3] = {P0[0] - k.c[0], P0[1] - k.c[1], P0[2] - k.c[2]};
        double a[3];
        for (int r = 0; r < 3; ++r) a[r] = k.rt[r * 3] * d[0] + k.rt[r * 3 + 1] * d[1] + k.rt[r * 3 + 2] * d[2];
        const double xn = (k.u - k.cx) / k.fx, yn = -(k.v - k.cy) / k.fy;
        const double rows[2][4] = {{k.rt[0] + xn * k.rt[6], k.rt[1] + xn * k.rt[7], k.rt[2] + xn * k.rt[8], -(a[0] + xn * a[2])},
                                   {k.rt[3] + yn * k.rt[6], k.rt[4] + yn * k.rt[7], k.rt[5] + yn * k.rt[8], -(a[1] + yn * a[2])}};
        for (const auto& row : rows)
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) A[i][j] += row[i] * row[j];
                b[i] += row[i] * row[3];
            }
    }
    return solve<3>(A, b, t);
}

std::uint32_t branches(const std::vector<Corner>& cs, std::span<AlignmentFit> out) {
    if (cs.empty() || out.empty()) return 0;
    std::array<double, kScanSteps> scan{};
    std::array<std::array<double, 3>, kScanSteps> shifts{};
    for (std::uint32_t i = 0; i < kScanSteps; ++i) {
        const double yaw = -kPi + 2 * kPi * static_cast<double>(i) / kScanSteps;
        double t[3] = {0, 0, 0};
        if (!shift_at(cs, yaw, t)) { scan[i] = 1e300; continue; }
        const double p[4] = {yaw, t[0], t[1], t[2]};
        scan[i] = cost(cs, p, true);
        shifts[i] = {t[0], t[1], t[2]};
    }
    std::vector<std::uint32_t> minima;
    for (std::uint32_t i = 0; i < kScanSteps; ++i) {
        const double prev = scan[(i + kScanSteps - 1) % kScanSteps], next = scan[(i + 1) % kScanSteps];
        if (scan[i] <= prev && scan[i] < next && scan[i] < kBehind) minima.push_back(i);
    }
    std::stable_sort(minima.begin(), minima.end(), [&](std::uint32_t a, std::uint32_t b) { return scan[a] < scan[b]; });
    if (minima.size() > 6) minima.resize(6);
    std::vector<AlignmentFit> fits;
    for (const std::uint32_t i : minima) {
        const AlignmentFit f = refine(cs, {-kPi + 2 * kPi * static_cast<double>(i) / kScanSteps, shifts[i][0], shifts[i][1], shifts[i][2]}, 20);
        if (!f.ok) continue;
        bool same = false;
        for (AlignmentFit& g : fits) {
            const double dy = std::fabs(wrap(g.alignment.yaw - f.alignment.yaw));
            const double dt = std::fabs(g.alignment.x - f.alignment.x) + std::fabs(g.alignment.y - f.alignment.y) + std::fabs(g.alignment.z - f.alignment.z);
            if (dy < kPi / 180 && dt < 0.05) {
                same = true;
                if (f.sse < g.sse) g = f;
                break;
            }
        }
        if (!same) fits.push_back(f);
    }
    std::stable_sort(fits.begin(), fits.end(), [](const AlignmentFit& a, const AlignmentFit& b) { return a.sse < b.sse; });
    const std::size_t n = std::min(fits.size(), out.size());
    for (std::size_t i = 0; i < n; ++i) out[i] = fits[i];
    return static_cast<std::uint32_t>(n);
}

}  // namespace

const MapMarker* MarkerMap::find(std::uint32_t id) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = std::lower_bound(markers.begin(), markers.end(), id, [](const MapMarker& m, std::uint32_t v) { return m.id < v; });
    return it != markers.end() && it->id == id ? &*it : nullptr;
}

std::string marker_map_json(const MarkerMap& map) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Array list;
    for (const MapMarker& m : map.markers) {
        const Vec3 p = m.pose.position;
        const Quat q = m.pose.rotation;
        list.push_back(Value(Object{{"id", Value(static_cast<std::int64_t>(m.id))}, {"size", Value(D(m.size))}, {"position", Value(Array{Value(D(p.x)), Value(D(p.y)), Value(D(p.z))})},
                                    {"rotation", Value(Array{Value(D(q.x)), Value(D(q.y)), Value(D(q.z)), Value(D(q.w))})},
                                    {"sigma_position", Value(D(m.sigma_position))}, {"sigma_yaw", Value(D(m.sigma_yaw))}}));
    }
    return core::json::write(Value(Object{{"markers", Value(std::move(list))}}));
}

bool unit_rotation(const Quat& q) noexcept {
    const double n = std::sqrt(D(q.x) * D(q.x) + D(q.y) * D(q.y) + D(q.z) * D(q.z) + D(q.w) * D(q.w));
    return std::fabs(n - 1) < 1e-3;
}

Status parse_marker_map(std::string_view json, MarkerMap& out, std::string& error) {
    out = {};
    std::vector<MarkerPlacement> list;
    if (parse_marker_list(json, list, error) != Status::Ok) {
        error = "marker map: " + error;
        return Status::Corrupt;
    }
    core::json::Value root;
    core::json::ParseError pe;
    (void)core::json::parse(json, root, pe);
    const core::json::Value* entries = root.find("markers");
    for (std::size_t i = 0; i < list.size(); ++i) {
        MapMarker m;
        m.id = list[i].id;
        m.size = list[i].size;
        m.pose = list[i].pose;
        if (!unit_rotation(m.pose.rotation)) { error = "marker map: entry " + std::to_string(i) + " has a rotation that is not a unit quaternion"; return Status::Corrupt; }
        const core::json::Value& e = entries->as_array()[i];
        for (const auto& [key, dst] : {std::pair<const char*, float*>{"sigma_position", &m.sigma_position}, {"sigma_yaw", &m.sigma_yaw}}) {
            const core::json::Value* v = e.find(key);
            if (v == nullptr) continue;
            const double limit = std::string_view(key) == "sigma_yaw" ? 360.0 : 1000.0;
            if (!v->is_number() || !(v->as_double() >= 0 && v->as_double() <= limit)) { error = std::string("marker map: entry ") + std::to_string(i) + " has a " + key + " outside 0 to " + std::to_string(static_cast<int>(limit)); return Status::Corrupt; }
            *dst = static_cast<float>(v->as_double());
        }
        out.markers.push_back(m);
    }
    std::stable_sort(out.markers.begin(), out.markers.end(), [](const MapMarker& a, const MapMarker& b) { return a.id < b.id; });
    for (std::size_t i = 1; i < out.markers.size(); ++i)
        if (out.markers[i].id == out.markers[i - 1].id) { error = "marker map: id " + std::to_string(out.markers[i].id) + " appears twice"; return Status::Corrupt; }
    return Status::Ok;
}

Status read_marker_map(std::string_view path, MarkerMap& out, std::string& error) {
    std::string text;
    if (!platform::read_text(path, text)) {
        error = "cannot read " + std::string(path);
        return Status::Io;
    }
    return parse_marker_map(text, out, error);
}

Pose alignment_pose(const Alignment& a) noexcept {
    double s = 0, c = 0;
    core::detmath::sincos(a.yaw / 2, s, c);
    return {{static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z)}, {0, static_cast<float>(s), 0, static_cast<float>(c)}};
}

Alignment alignment_of(const Pose& p) noexcept {
    // the yaw of the rotation's +z axis projected onto the ground
    const Vec3 z = rotate(p.rotation, {0, 0, 1});
    return {core::detmath::atan2(D(z.x), D(z.z)), D(p.position.x), D(p.position.y), D(p.position.z)};
}

namespace {

// An alignment moved as an anchor moved from then to now, turned about the anchor by the move's yaw only: a tilt of the anchor moves nothing at it.
Alignment carry_with(const Pose& then, const Pose& now, const Alignment& a) {
    const double turn = alignment_of({{}, compose(now, inverse(then)).rotation}).yaw;
    double s = 0, c = 0;
    core::detmath::sincos(turn, s, c);
    const double ox = a.x - D(then.position.x), oy = a.y - D(then.position.y), oz = a.z - D(then.position.z);
    return {wrap(a.yaw + turn), D(now.position.x) + c * ox + s * oz, D(now.position.y) + oy, D(now.position.z) - s * ox + c * oz};
}

// The move from one alignment to another applied to a third: the anchors' step carried to every alignment the localiser keeps.
Alignment moved_like(const Alignment& from, const Alignment& to, const Alignment& a) {
    return alignment_of(compose(compose(alignment_pose(to), inverse(alignment_pose(from))), alignment_pose(a)));
}

}  // namespace

AlignmentFit refine_alignment(std::span<const Sighting> sightings, const Alignment& start, std::uint32_t max_iterations, double prior_yaw_sigma) noexcept {
    std::vector<Corner> cs;
    corners_of(sightings, cs);
    return refine(cs, start, max_iterations, prior_yaw_sigma > 0 ? kPriorPx / prior_yaw_sigma : 0);
}

std::uint32_t alignment_branches(std::span<const Sighting> sightings, std::span<AlignmentFit> out) noexcept {
    std::vector<Corner> cs;
    corners_of(sightings, cs);
    return branches(cs, out);
}

struct RouteLocaliser::Impl {
    MarkerMap map;
    RouteOptions options;
    RouteState state = RouteState::Searching;
    bool visible = false;
    Pose pose{};
    bool placed = false;
    Alignment measured{};         // the last accepted measurement, in the world of now
    RouteStats stats;
    std::vector<RouteMeasurement> out;
    std::uint32_t rejected_in_a_row = 0;
    bool warned_unmatched = false;
    double rate[4]{};              // the filter's derivative estimates: yaw, x, y, z per second
    bool primed = false;
    std::int64_t filtered_ns = 0;
    double sigma_px = 1;           // the usual corner miss of the held alignment
    std::int64_t disagreed_ns = -1;
    Alignment pending{};           // the held-back measurement
    std::vector<std::uint32_t> last_ids, ids;  // the markers of the accepted measurement before, and of this one
    Alignment raw{};               // the last accepted measurement unfiltered, in the world of now: the filter's derivative and the yaw prior start from it
    bool have_raw = false;
    std::int64_t raw_ns = 0;
    std::int64_t last_frame_ns = INT64_MIN;  // a frame time going back is a new time base: a looped replay
    bool anchored = false;         // the held alignment rides on a tracking anchor this step
    Pose predicted{};              // the alignment of this step before its measurements
    struct Pending {
        std::int64_t t = 0;        // the frame of a measurement accepted while the camera did not track, to be anchored once it does
        Alignment at{};            // in the world of that frame
        std::vector<std::uint32_t> ids;
    };
    std::optional<Pending> pending_anchor;
    std::vector<std::pair<std::uint64_t, AnchorInfo>> anchors_now;  // the held anchors' poses read once per step
    Vec3 last_camera{};
    bool has_camera = false;
    double travel = 0;
    struct FrameRecord {
        std::int64_t t = 0;
        Pose sensor{};
        Intrinsics k{};
        bool usable = false;
        bool tracking = false;
        std::vector<std::pair<std::uint64_t, Pose>> anchors;  // the held anchors' poses at the frame: a late measurement moves into the world of now
    };
    std::array<FrameRecord, kRing> ring{};
    std::size_t ring_next = 0;
    std::deque<std::pair<std::int64_t, std::vector<Sighting>>> window;  // the sightings of the latest frames by frame time
    struct Held {
        std::uint64_t anchor = 0;
        Pose then{};       // the anchor's pose at the marker's last measurement
        Alignment at{};    // and the alignment then
        std::int64_t measured_ns = 0;
    };
    std::map<std::uint32_t, Held> held;  // by marker id
    Session* anchored_on = nullptr;
    std::vector<Corner> scratch;
    std::vector<Sighting> group;

    void restart(Session* session);

    const FrameRecord* frame_at(std::int64_t t, bool any = false) const {
        for (const FrameRecord& r : ring)
            if (r.t == t && (r.usable || any)) return &r;
        return nullptr;
    }

    const AnchorInfo* anchor_now(std::uint64_t id) const {
        for (const auto& [key, info] : anchors_now)
            if (key == id) return info.tracking == TrackingState::Tracking ? &info : nullptr;
        return nullptr;
    }

    void read_anchors(const Session& session) {
        anchors_now.clear();
        if (anchored_on != &session) return;
        for (const auto& [id, h] : held) {
            AnchorInfo info;
            if (session.anchor(h.anchor, info) == Status::Ok) anchors_now.emplace_back(h.anchor, info);
        }
    }

    void forget_anchors(Session* session) {
        if (session != nullptr && session == anchored_on)
            for (const auto& [id, h] : held) (void)session->remove_anchor(h.anchor);
        held.clear();
        anchors_now.clear();
        anchored_on = nullptr;
        pending_anchor.reset();
        stats.anchors = 0;
    }

    // An alignment between the world of frame t and the world of now (back: now to then), through a held anchor ARCore moved since.
    Alignment carry(const Session& session, const Alignment& a, std::int64_t t, bool back = false) const {
        const FrameRecord* r = frame_at(t);
        if (r == nullptr || anchored_on != &session) return a;
        for (const auto& [id, then] : r->anchors)
            if (const AnchorInfo* info = anchor_now(id); info != nullptr) return back ? carry_with(info->pose, then, a) : carry_with(then, info->pose, a);
        return a;
    }

    // One-euro filter (Casiez, Roussel, Vogel, CHI 2012) on the yaw and the pivot's place, so a station's content has no lever to the route's origin.
    Alignment blend(const Alignment& from_a, const Alignment& m_a, const Alignment& last_a, Vec3 pivot, double te) {
        const Vec3 pf = apply(alignment_pose(from_a), pivot), pm = apply(alignment_pose(m_a), pivot), pl = apply(alignment_pose(last_a), pivot);
        const Alignment from{from_a.yaw, D(pf.x), D(pf.y), D(pf.z)}, m{m_a.yaw, D(pm.x), D(pm.y), D(pm.z)}, last{last_a.yaw, D(pl.x), D(pl.y), D(pl.z)};
        auto alpha = [te](double hz) { return 1.0 / (1.0 + 1.0 / (2 * kPi * hz) / te); };
        const double d = D(options.derivative_cutoff_hz);
        // the speed of the measurements themselves (the authors' implementations), so the cutoff does not grow with the frame rate
        const double speed_now[4] = {wrap(m.yaw - last.yaw) / te, (m.x - last.x) / te, (m.y - last.y) / te, (m.z - last.z) / te};
        for (int i = 0; i < 4; ++i) rate[i] += alpha(d) * (speed_now[i] - rate[i]);
        const double speed = std::sqrt(rate[1] * rate[1] + rate[2] * rate[2] + rate[3] * rate[3]);
        const double ft = D(options.min_cutoff_hz) + D(options.beta) * speed, fy = D(options.yaw_min_cutoff_hz) + D(options.yaw_beta) * std::fabs(rate[0]);
        const double at = alpha(ft), ay = alpha(fy), lag = 1000 / (2 * kPi * ft);
        stats.lag_sum_ms += lag, stats.yaw_lag_sum_ms += 1000 / (2 * kPi * fy), stats.lag_max_ms = std::max(stats.lag_max_ms, lag);
        ++stats.blends;
        const double yaw = wrap(from.yaw + ay * wrap(m.yaw - from.yaw));
        double sn = 0, cs = 0;
        core::detmath::sincos(yaw, sn, cs);
        const double px = D(pivot.x), pz = D(pivot.z);
        return {yaw, from.x + at * (m.x - from.x) - (cs * px + sn * pz), from.y + at * (m.y - from.y) - D(pivot.y), from.z + at * (m.z - from.z) - (-sn * px + cs * pz)};
    }

    // The held alignment after a measurement m (world of now): blended, held back at a first disagreement, snapped at a second.
    Alignment steady(const Session& session, const Alignment& m, std::int64_t t, bool acquired, RouteMeasurement& rec) {
        // a new branch while localised goes through the snap rule like any disagreement: one frame never moves the route
        const bool reset_filter = acquired && !(placed && state == RouteState::Localised && options.filter && primed);
        const Alignment prev = placed ? alignment_of(pose) : m;
        rec.travel_m = travel;
        travel = 0;
        const Alignment then = carry(session, prev, t, true);
        const double p[4] = {then.yaw, then.x, then.y, then.z};
        rec.residual_px = scratch.empty() ? 0 : std::sqrt(cost(scratch, p) / static_cast<double>(2 * scratch.size()));
        for (const Sighting& g : group) {
            const Vec3 a = apply(alignment_pose(m), g.marker.pose.position), b = apply(alignment_pose(prev), g.marker.pose.position);
            rec.correction_m += std::sqrt((D(a.x) - D(b.x)) * (D(a.x) - D(b.x)) + (D(a.y) - D(b.y)) * (D(a.y) - D(b.y)) + (D(a.z) - D(b.z)) * (D(a.z) - D(b.z))) /
                                static_cast<double>(group.size());
        }
        Alignment next = m;
        if (!options.filter || !primed || reset_filter) {
            for (double& r : rate) r = 0;
            primed = true;
            disagreed_ns = -1;
        } else if (const double limit = std::max(3 * sigma_px, D(options.snap_px)); rec.residual_px > limit) {
            // the second disagreement in a row snaps: within the window, or later when it agrees with the one held back
            bool again = disagreed_ns >= 0 && t - disagreed_ns <= options.snap_window_ns;
            if (!again && disagreed_ns >= 0 && !scratch.empty()) {
                const Alignment q = carry(session, pending, t, true);
                const double pq[4] = {q.yaw, q.x, q.y, q.z};
                again = std::sqrt(cost(scratch, pq) / static_cast<double>(2 * scratch.size())) <= limit;
            }
            if (again) {
                for (double& r : rate) r = 0;
                rec.snapped = true;
                ++stats.snaps;
                disagreed_ns = -1;
            } else {
                next = prev;
                rec.held_back = true;
                ++stats.held_back;
                disagreed_ns = t;
                pending = m;
            }
        } else {
            disagreed_ns = -1;
            sigma_px = std::sqrt(0.9 * sigma_px * sigma_px + 0.1 * rec.residual_px * rec.residual_px);
            double c[3] = {0, 0, 0};
            for (const Sighting& g : group) c[0] += D(g.marker.pose.position.x), c[1] += D(g.marker.pose.position.y), c[2] += D(g.marker.pose.position.z);
            const double n = static_cast<double>(std::max<std::size_t>(1, group.size()));
            const Vec3 pivot{static_cast<float>(c[0] / n), static_cast<float>(c[1] / n), static_cast<float>(c[2] / n)};
            next = blend(prev, m, have_raw ? raw : prev, pivot, std::max(1e-3, static_cast<double>(t - filtered_ns) / 1e9));
        }
        filtered_ns = t;
        return next;
    }

    void accept(Session& session, const AlignmentFit& fit, std::int64_t t, bool acquired) {
        const std::int64_t t0 = platform::monotonic_ns();
        RouteMeasurement rec{t, fit.alignment, fit.rms_px, fit.yaw_sigma, static_cast<std::uint32_t>(group.size()), true, acquired};
        rec.delivered_ns = session.frame().timestamp_ns;
        ids.clear();
        for (const Sighting& g : group) ids.push_back(g.marker.id);
        rec.new_markers = true;
        for (const std::uint32_t id : ids) rec.new_markers = rec.new_markers && std::find(last_ids.begin(), last_ids.end(), id) == last_ids.end();
        last_ids = ids;
        const Alignment now = carry(session, fit.alignment, t);
        measured = steady(session, now, t, acquired, rec);
        if (!rec.held_back) raw = now, have_raw = true, raw_ns = t;
        rejected_in_a_row = 0;
        pose = alignment_pose(measured);
        placed = true;
        state = RouteState::Localised;
        ++stats.measurements;
        if (acquired) ++stats.acquisitions;
        out.push_back(rec);
        const auto timed = [&] {
            const std::int64_t spent = platform::monotonic_ns() - t0;
            stats.filter_ns += spent, stats.filter_max_ns = std::max(stats.filter_max_ns, spent), ++stats.filters;
        };
        if (!options.anchors || rec.held_back) return timed();
        if (anchored_on != &session) forget_anchors(nullptr), anchored_on = &session;
        pending_anchor.reset();
        if (session.frame().tracking == TrackingState::Tracking) anchor(session, measured, t, ids);
        else pending_anchor = Pending{t, carry(session, measured, t, true), ids};
        timed();
    }

    // The measured markers' anchors take the alignment a at measurement t; one missing is made.
    void anchor(Session& session, const Alignment& a, std::int64_t t, const std::vector<std::uint32_t>& markers) {
        const Pose ap = alignment_pose(a);
        for (const std::uint32_t mid : markers) {
            const MapMarker* mm = map.find(mid);
            if (mm == nullptr) continue;
            auto it = held.find(mid);
            AnchorInfo info;
            // a held anchor ARCore paused (a new map after a loss) is made anew on a tracking frame, so the measurement anchors the route
            const bool paused = it != held.end() && session.frame().tracking == TrackingState::Tracking && session.anchor(it->second.anchor, info) == Status::Ok &&
                                info.tracking != TrackingState::Tracking;
            if (paused) (void)session.remove_anchor(it->second.anchor), held.erase(it), it = held.end();
            if (it == held.end() || session.anchor(it->second.anchor, info) != Status::Ok) {
                std::uint64_t id = 0;
                if (session.create_anchor(compose(ap, mm->pose), 0, id) != Status::Ok || session.anchor(id, info) != Status::Ok) continue;
                it = held.insert_or_assign(mid, Held{id, {}, {}, 0}).first;
            }
            if (info.tracking != TrackingState::Tracking) continue;
            it->second.then = info.pose;
            it->second.at = a;
            it->second.measured_ns = t;
            anchored = true;
        }
        stats.anchors = static_cast<std::uint32_t>(held.size());
        read_anchors(session);
    }

    bool decided(const AlignmentFit* b, std::uint32_t n) const {
        return n > 0 && b[0].rms_px <= D(options.accept_px) && b[0].yaw_sigma <= D(options.commit_yaw_deg) * kPi / 180 &&
               (n == 1 || b[1].sse >= D(options.ambiguity_ratio) * b[0].sse);
    }
    void gather() {
        std::vector<Sighting> all;
        for (const auto& w : window) all.insert(all.end(), w.second.begin(), w.second.end());
        scratch.clear();
        corners_of(all, scratch);
    }
    void reject(std::int64_t t, const AlignmentFit& f) {
        out.push_back({t, f.alignment, f.rms_px, f.yaw_sigma, static_cast<std::uint32_t>(group.size()), false, false});
        out.back().delivered_ns = delivered_now;
    }
    std::int64_t delivered_now = 0;

    // Localised: this frame alone from the prior; searching: the window.
    void measure(Session& session, std::int64_t t) {
        AlignmentFit b[2];
        if (state == RouteState::Localised) {
            window.clear();
            scratch.clear();
            corners_of(group, scratch);
            // the prior widens by its spread per second since the measurement it is centred on: ARCore's unseen turn grows with time
            const double stale = have_raw ? std::max(0.0, static_cast<double>(t - raw_ns) / 1e9) : 0;
            const double w = options.prior_yaw_deg > 0 ? kPriorPx / (D(options.prior_yaw_deg) * (1 + stale) * kPi / 180) : 0;
            // the prior is the last measurement (not the filtered alignment, which lags it) in the world of the frame the corners are in
            const AlignmentFit fit = refine(scratch, carry(session, have_raw ? raw : alignment_of(pose), t, true), 12, w);
            if (fit.ok && fit.rms_px <= D(options.accept_px)) return accept(session, fit, t, false);
            // the prior does not explain the corners: a new branch from this frame, which the snap rule holds back once
            const std::uint32_t n = branches(scratch, b);
            if (decided(b, n)) return accept(session, b[0], t, true);
            ++stats.rejected;
            reject(t, n > 0 ? b[0] : fit);
            if (++rejected_in_a_row >= std::max(1u, options.search_after)) state = RouteState::Searching, rejected_in_a_row = 0, ++stats.searches;
            return;
        }
        window.emplace_back(t, group);
        while (window.size() > std::max(1u, options.window) || window.front().first < t - kWindowNs) window.pop_front();
        gather();
        const std::uint32_t n = branches(scratch, b);
        if (decided(b, n)) {
            window.clear();
            scratch.clear();
            corners_of(group, scratch);
            return accept(session, b[0], t, true);
        }
        ++stats.ambiguous;
        reject(t, n > 0 ? b[0] : AlignmentFit{});
    }

    // The alignment as of now: the anchors of the latest measurement carry it (the one nearest to the camera); without one tracking, it holds.
    void place(Session& session, const Frame& f) {
        if (state != RouteState::Localised) return;
        const Alignment before = placed ? alignment_of(pose) : measured;
        Alignment a = before, base = before;  // base: where raw stands before the anchors' move of this step
        if (pending_anchor && f.tracking == TrackingState::Tracking && anchored_on == &session) {
            // a measurement accepted while the camera did not track: carried from its frame's world into this one, then anchored
            Pending p = std::move(*pending_anchor);
            pending_anchor.reset();
            const Alignment carried = carry(session, p.at, p.t);
            raw = moved_like(before, carried, raw), measured = carried, base = carried;
            anchor(session, carried, p.t, p.ids);
        }
        double best = 0;
        std::int64_t latest = 0;
        anchored = false;
        if (anchored_on == &session)
            for (const auto& [id, h] : held) {
                const AnchorInfo* info = h.measured_ns == 0 ? nullptr : anchor_now(h.anchor);
                if (info == nullptr) continue;
                const double dx = D(info->pose.position.x) - D(f.camera.position.x), dy = D(info->pose.position.y) - D(f.camera.position.y),
                             dz = D(info->pose.position.z) - D(f.camera.position.z);
                const double d = dx * dx + dy * dy + dz * dz;
                if (!anchored || h.measured_ns > latest || (h.measured_ns == latest && d < best)) {
                    best = d, latest = h.measured_ns, anchored = true;
                    a = carry_with(h.then, info->pose, h.at);
                }
            }
        if (have_raw && anchored) raw = moved_like(base, a, raw);
        pose = alignment_pose(a);
        placed = true;
    }

    // Shown: localised and tracking, and once anchors hold the route, riding on one that tracks (after a loss ARCore may track in a new map).
    bool shown(bool tracking) const {
        if (state != RouteState::Localised) return false;
        if (!tracking) return !options.hide_while_not_tracking;
        const bool held_by_anchors = options.anchors && std::any_of(held.begin(), held.end(), [](const auto& h) { return h.second.measured_ns != 0; });
        return !held_by_anchors || anchored || pending_anchor.has_value();
    }
};

RouteLocaliser::RouteLocaliser() : impl_(std::make_unique<Impl>()) {}
RouteLocaliser::~RouteLocaliser() = default;

void RouteLocaliser::configure(MarkerMap map, const RouteOptions& options) {
    std::stable_sort(map.markers.begin(), map.markers.end(), [](const MapMarker& a, const MapMarker& b) { return a.id < b.id; });
    impl_->map = std::move(map);
    impl_->options = options;
}

void RouteLocaliser::reset(Session* session) {
    Impl& m = *impl_;
    m.restart(session);
    m.out.clear();
}

void RouteLocaliser::Impl::restart(Session* session) {
    Impl& m = *this;
    m.forget_anchors(session);
    m.have_raw = false;
    m.anchored = false;
    m.last_frame_ns = INT64_MIN;
    m.state = RouteState::Searching;
    m.visible = false;
    m.pose = {};
    m.placed = false;
    m.measured = {};
    m.rejected_in_a_row = 0;
    m.primed = false;
    m.disagreed_ns = -1;
    m.last_ids.clear();
    m.sigma_px = 1;
    for (double& r : m.rate) r = 0;
    m.has_camera = false;
    m.travel = 0;
    m.window.clear();
    m.ring = {};
}

void RouteLocaliser::update(Session& session, std::span<const Observation> observations) {
    Impl& m = *impl_;
    m.out.clear();
    const Frame& f = session.frame();
    const bool tracking = f.tracking == TrackingState::Tracking;
    if (f.new_image) {
        // frame times that go back start a new pass (a looped replay): nothing of the pass before holds in it
        if (f.timestamp_ns < m.last_frame_ns) m.restart(&session), ++m.stats.restarts;
        m.last_frame_ns = f.timestamp_ns;
    }
    m.read_anchors(session);
    if (f.new_image) {
        Impl::FrameRecord& r = m.ring[m.ring_next];
        m.ring_next = (m.ring_next + 1) % kRing;
        r = {f.timestamp_ns, f.sensor.physical, f.intrinsics, tracking && (f.sensor.present & kSensorPose) != 0 && f.intrinsics.fx > 0 && f.intrinsics.fy > 0, tracking, {}};
        for (const auto& [id, info] : m.anchors_now)
            if (info.tracking == TrackingState::Tracking) r.anchors.emplace_back(id, info.pose);
    }
    if (!tracking) m.window.clear();
    // the anchors' moves of this step first, so a measurement compares with the alignment of this step's world
    m.place(session, f);
    m.delivered_now = f.timestamp_ns;
    m.predicted = m.pose;
    if (f.new_image && tracking) {
        if (m.has_camera) {
            const double dx = D(f.camera.position.x) - D(m.last_camera.x), dy = D(f.camera.position.y) - D(m.last_camera.y), dz = D(f.camera.position.z) - D(m.last_camera.z);
            m.travel += std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        m.last_camera = f.camera.position;
        m.has_camera = true;
    }
    auto usable = [&m](const Observation& o) {
        bool finite = true;
        for (const Vec2& c : o.detection.corners) finite = finite && std::isfinite(c.x) && std::isfinite(c.y);
        return finite && m.map.find(o.detection.id) != nullptr;
    };
    bool any = false;
    for (const Observation& o : observations) any = any || usable(o);
    if (any) {
        const std::int64_t t0 = platform::monotonic_ns();
        // one measurement per frame, oldest frame first
        std::vector<std::int64_t> times;
        for (const Observation& o : observations)
            if (usable(o)) times.push_back(o.detection.frame_timestamp_ns);
        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end()), times.end());
        for (const std::int64_t t : times) {
            const Impl::FrameRecord* r = m.frame_at(t);
            if (r == nullptr) {
                // a frame that did not track has no measurement; one missing from the ring or without a sensor pose is counted
                const Impl::FrameRecord* seen = m.frame_at(t, true);
                if (seen != nullptr && !seen->tracking) continue;
                ++m.stats.unmatched;
                if (!m.warned_unmatched)
                    core::emit(core::Severity::Warning, "ar", "route: observations of a frame without a sensor pose or older than the last 64 frames are left out");
                m.warned_unmatched = true;
                continue;
            }
            m.group.clear();
            for (const Observation& o : observations) {
                if (o.detection.frame_timestamp_ns != t) continue;
                const MapMarker* mm = m.map.find(o.detection.id);
                if (mm == nullptr || !usable(o)) continue;
                // an id seen twice in one image is a second print or a false decode: neither sighting is trusted
                std::uint32_t seen = 0;
                for (const Observation& p : observations) seen += p.detection.frame_timestamp_ns == t && p.detection.id == mm->id && usable(p) ? 1u : 0u;
                if (seen > 1) {
                    bool counted = false;
                    for (const Observation& p : observations) {
                        if (&p == &o) break;
                        counted = counted || (p.detection.frame_timestamp_ns == t && p.detection.id == mm->id && usable(p));
                    }
                    if (!counted) ++m.stats.doubled;
                    continue;
                }
                Sighting s;
                s.marker = *mm;
                for (int i = 0; i < 4; ++i) s.corners[i] = o.detection.corners[i];
                s.sensor = r->sensor;
                s.intrinsics = r->k;
                m.group.push_back(s);
            }
            if (!m.group.empty()) m.measure(session, t);
        }
        const std::int64_t spent = platform::monotonic_ns() - t0;
        m.stats.solve_ns += spent;
        m.stats.solve_max_ns = std::max(m.stats.solve_max_ns, spent);
        ++m.stats.solves;
    }
    m.place(session, f);
    m.visible = m.shown(tracking);
    if (m.stats.first_observation_ns < 0 && any) m.stats.first_observation_ns = f.timestamp_ns;
    if (m.stats.first_visible_ns < 0 && m.visible) m.stats.first_visible_ns = f.timestamp_ns;
}

RouteState RouteLocaliser::state() const noexcept { return impl_->state; }
bool RouteLocaliser::visible() const noexcept { return impl_->visible; }
const Pose& RouteLocaliser::pose() const noexcept JAGE_LIFETIMEBOUND { return impl_->pose; }
const Pose& RouteLocaliser::predicted() const noexcept JAGE_LIFETIMEBOUND { return impl_->predicted; }
std::span<const RouteMeasurement> RouteLocaliser::measurements() const noexcept JAGE_LIFETIMEBOUND { return impl_->out; }
const RouteStats& RouteLocaliser::stats() const noexcept JAGE_LIFETIMEBOUND { return impl_->stats; }
const MarkerMap& RouteLocaliser::map() const noexcept JAGE_LIFETIMEBOUND { return impl_->map; }

void RouteLocaliser::expected_markers(const Frame& frame, float range, std::vector<PredictedMarker>& out) const {
    out.clear();
    const Impl& m = *impl_;
    if (!m.visible) return;
    std::vector<std::pair<double, PredictedMarker>> near;
    for (const MapMarker& mm : m.map.markers) {
        const Vec3 c = apply(m.pose, mm.pose.position);
        const double dx = D(c.x) - D(frame.camera.position.x), dy = D(c.y) - D(frame.camera.position.y), dz = D(c.z) - D(frame.camera.position.z);
        const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d > D(range)) continue;
        PredictedMarker p;
        p.id = mm.id;
        const float h = mm.size / 2;
        const Vec3 local[4] = {{-h, -h, 0}, {h, -h, 0}, {h, h, 0}, {-h, h, 0}};
        for (int i = 0; i < 4; ++i) p.corners[i] = apply(m.pose, apply(mm.pose, local[i]));
        near.emplace_back(d, p);
    }
    std::stable_sort(near.begin(), near.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [d, p] : near) out.push_back(p);
}

Status replay_route(const RouteReplayOptions& o, RouteReplay& out, std::string& error) {
    out = {};
    Session session;
    SessionConfig config;
    config.backend = BackendKind::Null;
    config.recording = o.recording;
    config.data = o.data;
    config.loop = o.laps > 1;
    Status s = session.open(config);
    if (s == Status::Ok) s = session.resume();
    std::atomic<std::int64_t> clock{1000000000};
    OracleOptions oracle;
    DetectorFunctions functions;
    if (!o.oracle.empty()) {
        oracle.markers = o.oracle;
        oracle.ns_per_pixel = D(o.oracle_ns_per_pixel);
        oracle.clock = &clock;
        functions = oracle_detector(oracle);
    }
    TrackerOptions to;
    to.lockstep = true;
    to.clock = &clock;
    to.record = false;
    MarkerTracker tracker;
    if (s == Status::Ok) s = tracker.start(session, functions, to);
    if (s != Status::Ok) {
        error = "the replay does not start: " + std::string(status_name(s));
        return s;
    }
    RouteLocaliser route;
    route.configure(o.map, o.route);
    constexpr std::int64_t kStep = 1000000000 / 60;
    std::uint64_t h = 0;
    std::uint32_t observed = 0, measured = 0, wraps = 0;
    std::int64_t last_frame_ns = INT64_MIN;
    std::deque<std::pair<std::int64_t, std::vector<Observation>>> late;  // observations by the step they reach the localiser
    std::vector<Observation> due;
    std::vector<PredictedMarker> expected;
    for (std::int64_t n = 1; session.state() == SessionState::Running; ++n) {
        clock.store(1000000000 + n * kStep);
        if (session.update(n * kStep) != Status::Ok) break;
        if (session.frame().new_image) {
            if (session.frame().timestamp_ns < last_frame_ns && ++wraps >= std::max(1u, o.laps)) break;
            last_frame_ns = session.frame().timestamp_ns;
        }
        tracker.update();
        late.emplace_back(n + static_cast<std::int64_t>(o.delay_steps), std::vector<Observation>(tracker.observations().begin(), tracker.observations().end()));
        due.clear();
        while (!late.empty() && late.front().first <= n) {
            due.insert(due.end(), late.front().second.begin(), late.front().second.end());
            late.pop_front();
        }
        route.update(session, due);
        if (o.predict) {
            route.expected_markers(session.frame(), 30, expected);
            tracker.predict(expected);
        }
        for (const Observation& ob : due)
            if (o.map.find(ob.detection.id) != nullptr) ++observed, out.detections.push_back(ob.detection);
        for (const RouteMeasurement& m : route.measurements()) {
            measured += m.accepted ? 1u : 0u;
            out.measurements.push_back(m);
        }
        const Frame& f = session.frame();
        if (!f.new_image) {
            if (!out.frames.empty()) out.frames.back().observed += observed, out.frames.back().measured += measured;
        } else {
            RouteFrame rf;
            rf.index = f.index;
            rf.timestamp_ns = f.timestamp_ns;
            rf.tracking = f.tracking == TrackingState::Tracking;
            rf.localised = route.state() == RouteState::Localised;
            rf.visible = route.visible();
            rf.observed = observed;
            rf.measured = measured;
            rf.alignment = route.pose();
            rf.predicted = route.predicted();
            rf.sensor = f.sensor.physical;
            rf.intrinsics = f.intrinsics;
            out.frames.push_back(rf);
        }
        observed = measured = 0;
        // the frame's state and the placed alignment, as this step shows them
        const std::uint8_t flags = static_cast<std::uint8_t>((route.state() == RouteState::Localised ? 1 : 0) | (route.visible() ? 2 : 0));
        h = core::xxh64(&flags, 1, h);
        h = core::xxh64(&route.pose(), sizeof(Pose), h);
    }
    tracker.stop();
    out.stats = route.stats();
    route.reset(&session);
    out.hash = h;
    return Status::Ok;
}

std::vector<PlacementError> placement_errors(const RouteReplay& replay, const RideTruth& truth, std::span<const Vec3> points, float range) {
    std::vector<PlacementError> out;
    for (const RouteFrame& f : replay.frames) {
        const Pose* e = truth.at(f.timestamp_ns);
        if (!f.visible || e == nullptr) continue;
        double worst = -1;
        for (const Vec3 p : points) {
            const Vec3 at = apply(*e, p), shown = apply(f.alignment, p);
            const double cx = D(at.x) - D(f.sensor.position.x), cy = D(at.y) - D(f.sensor.position.y), cz = D(at.z) - D(f.sensor.position.z);
            if (std::sqrt(cx * cx + cy * cy + cz * cz) > D(range)) continue;
            // only what the camera shows: in front of it and inside the image
            const Vec3 q = rotate({-f.sensor.rotation.x, -f.sensor.rotation.y, -f.sensor.rotation.z, f.sensor.rotation.w}, {static_cast<float>(cx), static_cast<float>(cy), static_cast<float>(cz)});
            if (!(q.z < 0)) continue;
            const double u = D(f.intrinsics.cx) + D(f.intrinsics.fx) * D(q.x) / -D(q.z), v = D(f.intrinsics.cy) - D(f.intrinsics.fy) * D(q.y) / -D(q.z);
            if (u < 0 || v < 0 || u > static_cast<double>(f.intrinsics.width) || v > static_cast<double>(f.intrinsics.height)) continue;
            const double dx = D(shown.x) - D(at.x), dy = D(shown.y) - D(at.y), dz = D(shown.z) - D(at.z);
            worst = std::max(worst, std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        if (worst >= 0) out.push_back({f.index, worst});
    }
    return out;
}

Quantiles quantiles(std::vector<double> v) {
    Quantiles q;
    q.n = v.size();
    if (v.empty()) return q;
    std::sort(v.begin(), v.end());
    double sq = 0;
    for (const double x : v) sq += x * x;
    q.rms = std::sqrt(sq / static_cast<double>(v.size()));
    q.p50 = MarkerLatency::quantile(v, 0.5);
    q.p95 = MarkerLatency::quantile(v, 0.95);
    q.max = v.back();
    return q;
}

namespace {

// Where a world point lands in a frame's image, in pixels at 1080 lines; false behind the camera.
bool image_point(const Pose& sensor, const Intrinsics& k, Vec3 world, double& u, double& v) {
    const Vec3 d{world.x - sensor.position.x, world.y - sensor.position.y, world.z - sensor.position.z};
    const Vec3 q = rotate({-sensor.rotation.x, -sensor.rotation.y, -sensor.rotation.z, sensor.rotation.w}, d);
    if (!(q.z < -1e-4f)) return false;
    const std::uint32_t side = std::min(k.width, k.height);
    const double scale = side > 0 ? 1080.0 / static_cast<double>(side) : 1;
    u = scale * (D(k.cx) + D(k.fx) * D(q.x) / -D(q.z));
    v = scale * (D(k.cy) - D(k.fy) * D(q.y) / -D(q.z));
    return true;
}

struct Sample {
    std::int64_t t = 0;
    double u = 0, v = 0;  // a signed residual, pixels at 1080 lines
};

// Band RMS of a series of (u, v) at its own rate (the median step): 256-sample Hann chunks of the contiguous runs (1.07 s or more), each chunk's
// mean removed, weighted by length; a band above half the rate reads 0.
std::vector<ResidualBand> residual_bands(const std::vector<Sample>& series) {
    const double edges[5] = {0, 2, 5, 10, 15};
    std::vector<ResidualBand> out;
    for (int b = 0; b < 4; ++b) out.push_back({edges[b], edges[b + 1], 0, 0});
    std::vector<std::int64_t> steps;
    for (std::size_t k = 1; k < series.size(); ++k)
        if (series[k].t > series[k - 1].t) steps.push_back(series[k].t - series[k - 1].t);
    if (steps.empty()) return out;
    std::nth_element(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(steps.size() / 2), steps.end());
    const double hz = 1e9 / static_cast<double>(steps[steps.size() / 2]);
    const std::int64_t gap = static_cast<std::int64_t>(1.5e9 / hz);
    std::vector<double> power(4, 0);
    std::uint64_t chunks = 0;
    double frames = 0;
    std::size_t i = 0;
    while (i < series.size()) {
        std::size_t j = i + 1;
        while (j < series.size() && series[j].t - series[j - 1].t <= gap && j - i < 256) ++j;
        const std::size_t n = j - i;
        // a run of 1.07 s at least: 32 samples at 30 Hz, 11 at 10 Hz, never fewer than 8
        if (n >= std::max<std::size_t>(8, core::saturate_cast<std::size_t>(std::ceil(hz * 32.0 / 30.0)))) {
            double mu = 0, mv = 0, wsum = 0;
            for (std::size_t k = 0; k < n; ++k) mu += series[i + k].u, mv += series[i + k].v;
            mu /= static_cast<double>(n), mv /= static_cast<double>(n);
            std::vector<double> xu(n), xv(n);
            for (std::size_t k = 0; k < n; ++k) {
                const double w = 0.5 - 0.5 * core::detmath::cos(2 * kPi * static_cast<double>(k) / static_cast<double>(n - 1));
                xu[k] = (series[i + k].u - mu) * w, xv[k] = (series[i + k].v - mv) * w;
                wsum += w * w;
            }
            for (std::size_t f = 1; f <= n / 2; ++f) {
                const double fhz = hz * static_cast<double>(f) / static_cast<double>(n);
                double ru = 0, iu = 0, rv = 0, iv = 0;
                for (std::size_t k = 0; k < n; ++k) {
                    double sn = 0, cs = 0;
                    core::detmath::sincos(2 * kPi * static_cast<double>(f * k % n) / static_cast<double>(n), sn, cs);
                    ru += xu[k] * cs, iu -= xu[k] * sn, rv += xv[k] * cs, iv -= xv[k] * sn;
                }
                // one-sided: the bins between 0 and Nyquist count twice, Nyquist itself once
                const double side = 2 * f == n ? 1 : 2;
                const double p = side * (ru * ru + iu * iu + rv * rv + iv * iv) / wsum;
                for (int b = 0; b < 4; ++b)
                    if (fhz > edges[b] && fhz <= edges[b + 1]) power[static_cast<std::size_t>(b)] += p;
            }
            ++chunks;
            frames += static_cast<double>(n);
        }
        i = j;
    }
    for (int b = 0; b < 4; ++b) {
        out[static_cast<std::size_t>(b)].chunks = chunks;
        out[static_cast<std::size_t>(b)].rms = frames > 0 ? std::sqrt(power[static_cast<std::size_t>(b)] / frames) : 0;
    }
    return out;
}

}  // namespace

RouteMetrics route_metrics(const RouteReplay& r, const MarkerMap& map, const RideTruth* truth, const RouteMetricsOptions& o) {
    RouteMetrics m;
    m.frames = r.frames.size();
    const std::int64_t start = r.frames.empty() ? 0 : r.frames.front().timestamp_ns;
    auto ms = [start](std::int64_t t) { return static_cast<double>(t - start) / 1e6; };
    std::map<std::int64_t, const RouteFrame*> by_time;
    std::map<std::uint64_t, const RouteFrame*> by_index;
    for (const RouteFrame& f : r.frames) {
        by_time[f.timestamp_ns] = &f;
        by_index[f.index] = &f;
        m.visible += f.visible ? 1u : 0u;
        m.visible_untracked += f.visible && !f.tracking ? 1u : 0u;
        if (m.first_observation_ms < 0 && f.observed > 0) m.first_observation_ms = ms(f.timestamp_ns);
        if (m.content_ms < 0 && f.visible) m.content_ms = ms(f.timestamp_ns);
    }
    if (m.first_observation_ms >= 0 && m.content_ms >= 0) m.time_to_content_ms = m.content_ms - m.first_observation_ms;
    // each detection against the alignment shown the frame before its own (its own already holds its measurement)
    std::vector<double> corner, jitter;
    std::vector<Sample> content_series;
    std::map<std::int64_t, Sample> corner_frames;  // the mean signed corner residual per frame
    std::map<std::int64_t, double> corner_count;
    std::map<std::pair<std::uint32_t, std::uint64_t>, std::pair<std::int64_t, std::array<double, 8>>> corner_vectors;  // by marker and frame index
    for (const Detection& d : r.detections) {
        const auto it = by_time.find(d.frame_timestamp_ns);
        const MapMarker* mm = map.find(d.id);
        if (it == by_time.end() || mm == nullptr || it->second->index == 0) continue;
        const auto held = by_index.find(it->second->index - 1);
        if (held == by_index.end() || !held->second->visible) continue;
        const RouteFrame& f = *it->second;
        // the alignment held for the detection's own frame, the anchors' moves of that step included, before its measurement
        const Pose& shown = f.predicted;
        const double h = D(mm->size) / 2;
        const Vec3 local[4] = {{static_cast<float>(-h), static_cast<float>(-h), 0}, {static_cast<float>(h), static_cast<float>(-h), 0}, {static_cast<float>(h), static_cast<float>(h), 0}, {static_cast<float>(-h), static_cast<float>(h), 0}};
        const std::uint32_t side = std::min(f.intrinsics.width, f.intrinsics.height);
        const double scale = side > 0 ? 1080.0 / static_cast<double>(side) : 1;
        double sq = 0;
        bool ok = true;
        std::array<double, 8> vec{};
        for (int c = 0; c < 4 && ok; ++c) {
            double u = 0, v = 0;
            ok = image_point(f.sensor, f.intrinsics, apply(shown, apply(mm->pose, local[c])), u, v);
            vec[static_cast<std::size_t>(2 * c)] = u - scale * D(d.corners[c].x), vec[static_cast<std::size_t>(2 * c + 1)] = v - scale * D(d.corners[c].y);
            sq += vec[static_cast<std::size_t>(2 * c)] * vec[static_cast<std::size_t>(2 * c)] + vec[static_cast<std::size_t>(2 * c + 1)] * vec[static_cast<std::size_t>(2 * c + 1)];
        }
        if (!ok) continue;
        corner_vectors[{d.id, f.index}] = {f.timestamp_ns, vec};
        corner.push_back(std::sqrt(sq / 4));
        Sample& fs = corner_frames[f.timestamp_ns];
        fs.t = f.timestamp_ns;
        for (int c = 0; c < 4; ++c) fs.u += vec[static_cast<std::size_t>(2 * c)], fs.v += vec[static_cast<std::size_t>(2 * c + 1)];
        corner_count[f.timestamp_ns] += 4;
    }
    std::vector<Sample> corner_series;
    for (auto& [t, fs] : corner_frames) corner_series.push_back({t, fs.u / corner_count[t], fs.v / corner_count[t]});
    m.corner_residual_px = quantiles(corner);
    // each marker's detection against its detection before, when that is at most kJitterGapNs older: the detections the recording has
    constexpr std::int64_t kJitterGapNs = 200000000;
    for (auto it = corner_vectors.begin(); it != corner_vectors.end(); ++it) {
        if (it == corner_vectors.begin()) continue;
        const auto before = std::prev(it);
        const std::int64_t dt = it->second.first - before->second.first;
        if (before->first.first != it->first.first || dt <= 0 || dt > kJitterGapNs) continue;
        const std::array<double, 8>& vec = it->second.second;
        const std::array<double, 8>& was = before->second.second;
        double worst = 0;
        for (int c = 0; c < 4; ++c)
            worst = std::max(worst, core::detmath::hypot(vec[static_cast<std::size_t>(2 * c)] - was[static_cast<std::size_t>(2 * c)], vec[static_cast<std::size_t>(2 * c + 1)] - was[static_cast<std::size_t>(2 * c + 1)]));
        jitter.push_back(worst);
    }
    if (truth != nullptr) {
        std::vector<Vec3> points = o.stations;
        for (const MapMarker& mm : map.markers) points.push_back(mm.pose.position);
        std::vector<double> px, cm, moves;
        std::map<std::size_t, std::pair<double, double>> last;  // the previous shown frame's residual per point
        std::uint64_t last_index = 0;
        bool have_last = false;
        for (const RouteFrame& f : r.frames) {
            const Pose* e = truth->at(f.timestamp_ns);
            if (e == nullptr) continue;
            if (m.oracle_entry_ms < 0 && f.tracking)
                for (const MarkerPlacement& mk : truth->markers) {
                    Vec2 c[4];
                    if (map.find(mk.id) == nullptr || !marker_corners(mk, compose(inverse(*e), f.sensor), f.intrinsics, c)) continue;
                    double edge = 1e30;
                    bool inside = true;
                    for (int i = 0; i < 4; ++i) {
                        inside = inside && c[i].x >= 0 && c[i].y >= 0 && c[i].x <= static_cast<float>(f.intrinsics.width) - 1 && c[i].y <= static_cast<float>(f.intrinsics.height) - 1;
                        edge = std::min(edge, core::detmath::hypot(D(c[(i + 1) % 4].x) - D(c[i].x), D(c[(i + 1) % 4].y) - D(c[i].y)));
                    }
                    if (inside && edge >= 16) m.oracle_entry_ms = ms(f.timestamp_ns);
                }
            if (!f.visible) {
                have_last = false;
                continue;
            }
            double worst_px = -1, worst_m = 0, worst_move = -1, su = 0, sv = 0, sn = 0;
            std::map<std::size_t, std::pair<double, double>> now;
            for (std::size_t pi = 0; pi < points.size(); ++pi) {
                const Vec3 p = points[pi];
                const Vec3 at = apply(*e, p), shown = apply(f.alignment, p);
                const double cx = D(at.x) - D(f.sensor.position.x), cy = D(at.y) - D(f.sensor.position.y), cz = D(at.z) - D(f.sensor.position.z);
                double u0 = 0, v0 = 0, u1 = 0, v1 = 0;
                if (std::sqrt(cx * cx + cy * cy + cz * cz) > D(o.range) || !image_point(f.sensor, f.intrinsics, at, u0, v0) || !image_point(f.sensor, f.intrinsics, shown, u1, v1)) continue;
                const std::uint32_t side = std::min(f.intrinsics.width, f.intrinsics.height);
                const double scale = side > 0 ? 1080.0 / static_cast<double>(side) : 1;
                if (u0 < 0 || v0 < 0 || u0 > scale * f.intrinsics.width || v0 > scale * f.intrinsics.height) continue;
                const double dx = D(shown.x) - D(at.x), dy = D(shown.y) - D(at.y), dz = D(shown.z) - D(at.z);
                worst_px = std::max(worst_px, core::detmath::hypot(u1 - u0, v1 - v0));
                worst_m = std::max(worst_m, std::sqrt(dx * dx + dy * dy + dz * dz));
                now[pi] = {u1 - u0, v1 - v0};
                su += u1 - u0, sv += v1 - v0, sn += 1;
                const auto before = last.find(pi);
                if (have_last && last_index + 1 == f.index && before != last.end())
                    worst_move = std::max(worst_move, core::detmath::hypot(u1 - u0 - before->second.first, v1 - v0 - before->second.second));
            }
            // a step that shows the same camera frame again is no move
            if (!(have_last && last_index == f.index)) {
                if (worst_move >= 0) moves.push_back(worst_move);
                last = std::move(now), last_index = f.index, have_last = true;
            }
            if (worst_px < 0) continue;
            px.push_back(worst_px);
            cm.push_back(worst_m * 100);
            content_series.push_back({f.timestamp_ns, su / sn, sv / sn});
        }
        m.content_residual_px = quantiles(px);
        jitter = std::move(moves);
        m.station_error_cm = quantiles(cm);
        if (m.oracle_entry_ms >= 0 && m.first_observation_ms >= 0) m.time_to_first_detection_ms = m.first_observation_ms - m.oracle_entry_ms;
    }
    m.jitter_px = quantiles(jitter);
    m.bands = residual_bands(truth != nullptr ? content_series : corner_series);
    std::vector<double> drift;
    const RouteMeasurement* disagree = nullptr;
    std::uint32_t between = 0;
    for (const RouteMeasurement& x : r.measurements) {
        if (!x.accepted) {
            between += disagree != nullptr ? 1u : 0u;
            continue;
        }
        if (!x.acquired && x.new_markers && x.travel_m >= 1) drift.push_back(x.correction_m * 100 / x.travel_m);
        m.snaps += x.snapped ? 1u : 0u;
        m.held_back += x.held_back ? 1u : 0u;
        if (x.held_back && disagree == nullptr) disagree = &x, between = 0;
        if (disagree != nullptr) ++between;
        if (x.snapped && disagree != nullptr) {
            m.replacement_ms.push_back(static_cast<double>(x.delivered_ns - disagree->timestamp_ns) / 1e6);
            m.replacement_detections.push_back(between);
            disagree = nullptr;
        } else if (!x.held_back && !x.snapped) {
            disagree = nullptr;
        }
    }
    m.drift_cm_per_m = quantiles(drift);
    return m;
}

}  // namespace jage::ar
