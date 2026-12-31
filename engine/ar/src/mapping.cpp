// Mapping: marker visits by corner adjustment, the pose graph over the visits of each tracking segment, the final adjustment, the check (manual 40).
#include "jage/ar/mapping.hpp"

#include <algorithm>
#include <cmath>

#include "jage/ar/recording.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kHuber = 2.0;  // pixels at 1080 lines
constexpr double kGauge = 1e12;

double D(float v) { return static_cast<double>(v); }

struct V3 {
    double x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(double s, V3 a) { return {s * a.x, s * a.y, s * a.z}; }
double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double norm(V3 a) { return std::sqrt(dot(a, a)); }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 vd(Vec3 v) { return {D(v.x), D(v.y), D(v.z)}; }
Vec3 vf(V3 v) { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }

// Rotation matrices row-major.
struct M3 {
    double m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
};
V3 mul(const M3& r, V3 v) { return {r.m[0] * v.x + r.m[1] * v.y + r.m[2] * v.z, r.m[3] * v.x + r.m[4] * v.y + r.m[5] * v.z, r.m[6] * v.x + r.m[7] * v.y + r.m[8] * v.z}; }
V3 mul_t(const M3& r, V3 v) { return {r.m[0] * v.x + r.m[3] * v.y + r.m[6] * v.z, r.m[1] * v.x + r.m[4] * v.y + r.m[7] * v.z, r.m[2] * v.x + r.m[5] * v.y + r.m[8] * v.z}; }
M3 mul(const M3& a, const M3& b) {
    M3 o;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) o.m[i * 3 + j] = a.m[i * 3] * b.m[j] + a.m[i * 3 + 1] * b.m[3 + j] + a.m[i * 3 + 2] * b.m[6 + j];
    return o;
}
M3 from_quat(Quat q) {
    const double x = D(q.x), y = D(q.y), z = D(q.z), w = D(q.w);
    return {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), 2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), 2 * (x * z - y * w),
             2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
}
Quat to_quat(const M3& r) {
    const double* m = r.m;
    double x = 0, y = 0, z = 0, w = 0;
    const double tr = m[0] + m[4] + m[8];
    if (tr > 0) {
        const double s = std::sqrt(tr + 1) * 2;
        w = s / 4, x = (m[7] - m[5]) / s, y = (m[2] - m[6]) / s, z = (m[3] - m[1]) / s;
    } else if (m[0] > m[4] && m[0] > m[8]) {
        const double s = std::sqrt(1 + m[0] - m[4] - m[8]) * 2;
        w = (m[7] - m[5]) / s, x = s / 4, y = (m[1] + m[3]) / s, z = (m[2] + m[6]) / s;
    } else if (m[4] > m[8]) {
        const double s = std::sqrt(1 + m[4] - m[0] - m[8]) * 2;
        w = (m[2] - m[6]) / s, x = (m[1] + m[3]) / s, y = s / 4, z = (m[5] + m[7]) / s;
    } else {
        const double s = std::sqrt(1 + m[8] - m[0] - m[4]) * 2;
        w = (m[3] - m[1]) / s, x = (m[2] + m[6]) / s, y = (m[5] + m[7]) / s, z = s / 4;
    }
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    if (w < 0) x = -x, y = -y, z = -z, w = -w;
    return {static_cast<float>(x / n), static_cast<float>(y / n), static_cast<float>(z / n), static_cast<float>(w / n)};
}
M3 yaw_matrix(double yaw) {
    double s = 0, c = 0;
    core::detmath::sincos(yaw, s, c);
    return {{c, 0, s, 0, 1, 0, -s, 0, c}};
}
// Rodrigues: the rotation by the vector's length about it.
M3 exp_map(V3 w) {
    const double a = norm(w);
    if (!(a > 1e-15)) return {{1, -w.z, w.y, w.z, 1, -w.x, -w.y, w.x, 1}};
    double s = 0, c = 0;
    core::detmath::sincos(a, s, c);
    const V3 k = (1 / a) * w;
    const double C = 1 - c;
    return {{c + k.x * k.x * C, k.x * k.y * C - k.z * s, k.x * k.z * C + k.y * s, k.y * k.x * C + k.z * s, c + k.y * k.y * C, k.y * k.z * C - k.x * s,
             k.z * k.x * C - k.y * s, k.z * k.y * C + k.x * s, c + k.z * k.z * C}};
}
double wrap(double a) {
    const double r = std::remainder(a, 2 * kPi);
    return r <= -kPi ? r + 2 * kPi : r;
}
// A marker's yaw: the ground direction of its +z axis.
double yaw_of(const M3& r) { return core::detmath::atan2(r.m[2], r.m[8]); }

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

// Dense Cholesky of an n x n symmetric positive definite matrix in place (lower), then solves for each right-hand side.
bool cholesky(std::vector<double>& a, std::size_t n) {
    for (std::size_t j = 0; j < n; ++j) {
        double d = a[j * n + j];
        for (std::size_t k = 0; k < j; ++k) d -= a[j * n + k] * a[j * n + k];
        if (!(d > 0)) return false;
        d = std::sqrt(d);
        a[j * n + j] = d;
        for (std::size_t i = j + 1; i < n; ++i) {
            double s = a[i * n + j];
            for (std::size_t k = 0; k < j; ++k) s -= a[i * n + k] * a[j * n + k];
            a[i * n + j] = s / d;
        }
    }
    return true;
}
void cholesky_solve(const std::vector<double>& l, std::size_t n, std::vector<double>& b) {
    for (std::size_t i = 0; i < n; ++i) {
        double s = b[i];
        for (std::size_t k = 0; k < i; ++k) s -= l[i * n + k] * b[k];
        b[i] = s / l[i * n + i];
    }
    for (std::size_t i = n; i-- > 0;) {
        double s = b[i];
        for (std::size_t k = i + 1; k < n; ++k) s -= l[k * n + i] * b[k];
        b[i] = s / l[i * n + i];
    }
}

// Scalar tridiagonal system: diag d, off-diagonal e (between i and i+1), right-hand side b; Thomas' algorithm.
bool tridiagonal(std::vector<double> d, const std::vector<double>& e, std::vector<double>& b) {
    const std::size_t n = d.size();
    for (std::size_t i = 1; i < n; ++i) {
        if (!(std::fabs(d[i - 1]) > 1e-300)) return false;
        const double f = e[i - 1] / d[i - 1];
        d[i] -= f * e[i - 1];
        b[i] -= f * b[i - 1];
    }
    if (n == 0 || !(std::fabs(d[n - 1]) > 1e-300)) return n == 0;
    b[n - 1] /= d[n - 1];
    for (std::size_t i = n - 1; i-- > 0;) b[i] = (b[i] - e[i] * b[i + 1]) / d[i];
    return true;
}

// One sighting's camera in the solve frame, its corners, and its time from the visit's (for the visit's drift velocity).
struct Cam {
    M3 rt;
    V3 c;
    double fx = 0, fy = 0, cx = 0, cy = 0, scale = 1;
    double uv[8]{};
    double dt = 0;
};
struct Pose6 {
    M3 r;
    V3 t;
    V3 u;  // the apparent velocity in a segment's AR world (ARCore's drift); zero in the route frame
};

// The 8 residuals of a sighting under a marker pose; false when a corner is behind the camera.
bool residuals(const Cam& k, const Pose6& p, double half, double (&r)[8]) {
    const double local[4][2] = {{-half, -half}, {half, -half}, {half, half}, {-half, half}};
    const V3 at = p.t + k.dt * p.u;
    for (int i = 0; i < 4; ++i) {
        const V3 X = mul(p.r, V3{local[i][0], local[i][1], 0}) + at;
        const V3 q = mul(k.rt, X - k.c);
        const double w = -q.z;
        if (!(w > 1e-4)) return false;
        r[2 * i] = k.scale * (k.cx + k.fx * q.x / w - k.uv[2 * i]);
        r[2 * i + 1] = k.scale * (k.cy - k.fy * q.y / w - k.uv[2 * i + 1]);
    }
    return true;
}

// Huber's cost of the corners plus the velocity's prior (u_weight pixels squared per (m/s) squared).
double cost(const std::vector<Cam>& cams, const Pose6& p, double half, bool robust, double u_weight = 0) {
    double s = u_weight * dot(p.u, p.u);
    for (const Cam& k : cams) {
        double r[8];
        if (!residuals(k, p, half, r)) { s += 1e8; continue; }
        for (const double e : r) s += !robust || std::fabs(e) <= kHuber ? e * e : 2 * kHuber * std::fabs(e) - kHuber * kHuber;
    }
    return s;
}

template <int N> Pose6 nudge(const Pose6& p, const double (&d)[N]) {
    Pose6 q{mul(exp_map({d[0], d[1], d[2]}), p.r), p.t + V3{d[3], d[4], d[5]}, p.u};
    if constexpr (N == 9) q.u = q.u + V3{d[6], d[7], d[8]};
    return q;
}

struct Fit6 {
    Pose6 pose;
    double cost = 0, rms = 0;
    double sigma_m = 0, sigma_yaw = 0;  // metres, radians
    bool ok = false;
};

// Levenberg-Marquardt over a turn in the solve frame and a shift (N 6), and the apparent velocity (N 9), Huber weights, forward differences.
template <int N> Fit6 adjust(const std::vector<Cam>& cams, Pose6 p, double half, std::uint32_t iterations, double u_weight = 0) {
    Fit6 f;
    double current = cost(cams, p, half, true, u_weight), lambda = 1e-3;
    auto normal = [&](const Pose6& at, double (&H)[N][N], double (&g)[N]) {
        for (int a = 0; a < N; ++a) {
            g[a] = a >= 6 ? u_weight * (a == 6 ? at.u.x : a == 7 ? at.u.y : at.u.z) : 0;
            for (int b = 0; b < N; ++b) H[a][b] = a == b && a >= 6 ? u_weight : 0;
        }
        for (const Cam& k : cams) {
            double r[8], J[8][N];
            if (!residuals(k, at, half, r)) continue;
            bool fine = true;
            for (int a = 0; a < N && fine; ++a) {
                double d[N] = {};
                const double h = a < 3 ? 1e-7 : a < 6 ? 1e-7 * std::max(1.0, norm(at.t)) : 1e-6;
                d[a] = h;
                double r2[8];
                fine = residuals(k, nudge<N>(at, d), half, r2);
                if (!fine) break;
                for (int e = 0; e < 8; ++e) J[e][a] = (r2[e] - r[e]) / h;
            }
            if (!fine) continue;
            for (int e = 0; e < 8; ++e) {
                const double w = std::fabs(r[e]) <= kHuber ? 1 : kHuber / std::fabs(r[e]);
                for (int a = 0; a < N; ++a) {
                    g[a] += w * J[e][a] * r[e];
                    for (int b = 0; b < N; ++b) H[a][b] += w * J[e][a] * J[e][b];
                }
            }
        }
    };
    for (std::uint32_t it = 0; it < iterations; ++it) {
        double H[N][N], g[N];
        normal(p, H, g);
        bool improved = false, converged = false;
        for (int attempt = 0; attempt < 8 && !improved; ++attempt) {
            double A[N][N], b[N], dx[N];
            for (int a = 0; a < N; ++a) {
                for (int c = 0; c < N; ++c) A[a][c] = H[a][c];
                A[a][a] += lambda * (H[a][a] + 1e-9);
                b[a] = -g[a];
            }
            if (!solve<N>(A, b, dx)) { lambda *= 10; continue; }
            const Pose6 next = nudge<N>(p, dx);
            const double c = cost(cams, next, half, true, u_weight);
            if (c < current) {
                double step = 0;
                for (const double v : dx) step += std::fabs(v);
                p = next, current = c, lambda = std::max(1e-9, lambda / 10), improved = true, converged = step < 1e-10;
            } else {
                lambda *= 10;
            }
        }
        if (!improved || converged) break;
    }
    f.pose = p;
    f.cost = cost(cams, p, half, false);
    f.ok = !cams.empty() && f.cost < 1e8;
    f.rms = cams.empty() ? 0 : std::sqrt(f.cost / static_cast<double>(8 * cams.size()));
    double H[N][N], g[N];
    normal(p, H, g);
    const double px2 = std::max(f.rms, 0.3) * std::max(f.rms, 0.3);
    double var[6] = {kPi, kPi, kPi, 1, 1, 1};
    for (int a = 0; a < 6; ++a) {
        double A[N][N], e[N] = {}, col[N];
        for (int i = 0; i < N; ++i)
            for (int j = 0; j < N; ++j) A[i][j] = H[i][j];
        e[a] = 1;
        if (solve<N>(A, e, col) && col[a] > 0) var[a] = col[a] * px2;
    }
    f.sigma_yaw = std::sqrt(var[1]);
    f.sigma_m = std::sqrt(std::max(var[3], std::max(var[4], var[5])));
    return f;
}

Cam cam_of(const Pose& sensor, const Intrinsics& k, const float* corners) {
    Cam c;
    c.rt = from_quat(sensor.rotation);
    for (int i = 0; i < 3; ++i)
        for (int j = i + 1; j < 3; ++j) std::swap(c.rt.m[i * 3 + j], c.rt.m[j * 3 + i]);
    c.c = vd(sensor.position);
    c.fx = D(k.fx), c.fy = D(k.fy), c.cx = D(k.cx), c.cy = D(k.cy);
    const std::uint32_t side = std::min(k.width, k.height);
    c.scale = side > 0 ? 1080.0 / static_cast<double>(side) : 1;
    for (int i = 0; i < 8; ++i) c.uv[i] = D(corners[i]);
    return c;
}

// A sighting: one detection in a frame that tracks.
struct Sight {
    std::uint32_t frame = 0;  // index into the pass's frames
    std::uint32_t id = 0;
    float corners[8]{};
    double edge = 0;          // the shortest edge in image pixels
    std::uint32_t copy = 0;   // two prints of one id in one image: which of them, followed from image to image
};

struct Visit {
    std::uint32_t pass = 0, segment = 0, id = 0;  // segment: numbered over all passes
    double t = 0;             // seconds: the mean time of its sightings
    double travel = 0;        // the camera's path in its segment at that time
    std::vector<std::uint32_t> sights;  // into its pass's sightings
    Pose6 pose;               // in its segment's AR world
    double yaw = 0;
    double sigma_m = 0, sigma_yaw = 0, rms = 0;
    bool used = true;
};

struct Prepared {
    std::vector<std::vector<Sight>> sights;     // per pass
    std::vector<Visit> visits;                  // by segment, then time
    std::uint32_t segments = 0, sightings = 0;
};

float size_of(const MappingOptions& o, std::uint32_t id) {
    for (const MarkerPlacement& m : o.sizes)
        if (m.id == id) return m.size;
    return o.size;
}

// A visit's marker in its segment's AR world: five turned starts facing the best sighting, each on a subset, then the best on all.
void solve_visit(const MappingPass& pass, const std::vector<Sight>& sights, Visit& v, double half, double u_sigma) {
    std::vector<Cam> all;
    std::size_t best = 0;
    for (std::size_t i = 0; i < v.sights.size(); ++i) {
        const Sight& s = sights[v.sights[i]];
        const MappingFrame& f = pass.frames[s.frame];
        all.push_back(cam_of(f.sensor, f.intrinsics, s.corners));
        all.back().dt = static_cast<double>(f.timestamp_ns) / 1e9 - v.t;
        if (s.edge > sights[v.sights[best]].edge) best = i;
    }
    const Cam& k = all[best];
    double u = 0, w = 0;
    for (int i = 0; i < 4; ++i) u += k.uv[2 * i] / 4, w += k.uv[2 * i + 1] / 4;
    const V3 ray_cam{(u - k.cx) / k.fx, -(w - k.cy) / k.fy, -1};
    const V3 ray = (1 / norm(ray_cam)) * mul_t(k.rt, ray_cam);
    const double depth = k.fx * 2 * half / std::max(1.0, sights[v.sights[best]].edge);
    const V3 at = k.c + depth * ray;
    V3 z = -1 * ray;
    if (std::sqrt(z.x * z.x + z.z * z.z) > 0.3) z = (1 / std::sqrt(z.x * z.x + z.z * z.z)) * V3{z.x, 0, z.z};
    V3 y = V3{0, 1, 0} - dot(V3{0, 1, 0}, z) * z;
    y = norm(y) > 1e-6 ? (1 / norm(y)) * y : V3{0, 0, 1};
    const V3 x = cross(y, z);
    const M3 facing{{x.x, y.x, z.x, x.y, y.y, z.y, x.z, y.z, z.z}};
    std::vector<Cam> subset;
    const std::size_t n = all.size(), take = std::min<std::size_t>(n, 16);
    for (std::size_t i = 0; i < take; ++i) subset.push_back(all[i * n / take]);
    Fit6 chosen;
    bool have = false;
    for (const double turn : {0.0, 40.0, -40.0, 75.0, -75.0}) {
        const Pose6 start{mul(yaw_matrix(turn * kPi / 180), facing), at, {}};
        const Fit6 f = adjust<6>(subset, start, half, 10);
        if (f.ok && (!have || f.cost < chosen.cost)) chosen = f, have = true;
    }
    // the prior on the velocity: a residual of 0.5 px at u_sigma
    const Fit6 f = adjust<9>(all, have ? chosen.pose : Pose6{facing, at, {}}, half, 30, 0.25 / (u_sigma * u_sigma));
    v.pose = f.pose;
    v.rms = f.rms;
    v.sigma_m = f.sigma_m;
    v.sigma_yaw = f.sigma_yaw;
    v.used = f.ok;
}

double shortest_edge(const float* c) {
    double e = 1e30;
    for (int i = 0; i < 4; ++i) {
        const double dx = D(c[2 * ((i + 1) % 4)]) - D(c[2 * i]), dy = D(c[2 * ((i + 1) % 4) + 1]) - D(c[2 * i + 1]);
        e = std::min(e, std::sqrt(dx * dx + dy * dy));
    }
    return e;
}

// One id seen more than once in an image is more than one print: each sighting goes to the print whose last place in the image, within
// visit_gap_s, is nearest, so each print gets visits of its own and find_duplicates sees them apart.
void assign_copies(const MappingPass& pass, const MappingOptions& o, std::vector<Sight>& sights) {
    struct Seen {
        std::uint32_t id = 0, copy = 0;
        double u = 0, v = 0;
        std::int64_t t = 0;
    };
    std::vector<Seen> last;
    std::vector<std::uint32_t> order(sights.size());
    for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        const std::int64_t ta = pass.frames[sights[a].frame].timestamp_ns, tb = pass.frames[sights[b].frame].timestamp_ns;
        return ta != tb ? ta < tb : sights[a].id < sights[b].id;
    });
    const auto gap = static_cast<std::int64_t>(std::clamp(D(o.visit_gap_s), 0.0, 1e6) * 1e9);
    for (std::size_t i = 0; i < order.size();) {
        std::size_t j = i + 1;
        while (j < order.size() && sights[order[j]].frame == sights[order[i]].frame && sights[order[j]].id == sights[order[i]].id) ++j;
        const std::int64_t t = pass.frames[sights[order[i]].frame].timestamp_ns;
        std::vector<std::uint32_t> taken;
        for (std::size_t k = i; k < j; ++k) {
            Sight& s = sights[order[k]];
            const double u = (D(s.corners[0]) + D(s.corners[2]) + D(s.corners[4]) + D(s.corners[6])) / 4, v = (D(s.corners[1]) + D(s.corners[3]) + D(s.corners[5]) + D(s.corners[7])) / 4;
            Seen* best = nullptr;
            double best_d = 0;
            for (Seen& seen : last) {
                if (seen.id != s.id || t - seen.t > gap || std::find(taken.begin(), taken.end(), seen.copy) != taken.end()) continue;
                const double d = (seen.u - u) * (seen.u - u) + (seen.v - v) * (seen.v - v);
                if (best == nullptr || d < best_d) best = &seen, best_d = d;
            }
            if (best == nullptr) {
                std::uint32_t copy = 0;
                while (std::find(taken.begin(), taken.end(), copy) != taken.end() ||
                       std::any_of(last.begin(), last.end(), [&](const Seen& x) { return x.id == s.id && x.copy == copy && t - x.t <= gap; }))
                    ++copy;
                last.push_back({s.id, copy, u, v, t});
                best = &last.back();
            }
            s.copy = best->copy;
            best->u = u, best->v = v, best->t = t;
            taken.push_back(s.copy);
        }
        i = j;
    }
}

// Sightings, tracking segments, the path, the visits and each visit's marker pose.
void prepare(std::span<const MappingPass> passes, const MappingOptions& o, Prepared& p) {
    for (std::uint32_t pi = 0; pi < passes.size(); ++pi) {
        const MappingPass& pass = passes[pi];
        std::vector<std::uint32_t> order(pass.frames.size());
        for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return pass.frames[a].timestamp_ns < pass.frames[b].timestamp_ns; });
        std::vector<double> travel(pass.frames.size(), 0);
        std::vector<std::uint32_t> segment(pass.frames.size(), UINT32_MAX);
        bool open = false;
        double path = 0;
        V3 last{};
        for (const std::uint32_t i : order) {
            const MappingFrame& f = pass.frames[i];
            if (!f.tracking) { open = false; continue; }
            const V3 c = vd(f.sensor.position);
            if (!open) open = true, ++p.segments, path = 0;
            else path += norm(c - last);
            last = c;
            travel[i] = path;
            segment[i] = p.segments - 1;
        }
        std::vector<std::pair<std::int64_t, std::uint32_t>> by_time;
        for (std::uint32_t i = 0; i < pass.frames.size(); ++i) by_time.emplace_back(pass.frames[i].timestamp_ns, i);
        std::stable_sort(by_time.begin(), by_time.end());
        std::vector<Sight> sights;
        for (const Detection& d : pass.detections) {
            const auto it = std::lower_bound(by_time.begin(), by_time.end(), std::pair<std::int64_t, std::uint32_t>{d.frame_timestamp_ns, 0});
            if (it == by_time.end() || it->first != d.frame_timestamp_ns || segment[it->second] == UINT32_MAX) continue;
            Sight s;
            s.frame = it->second;
            s.id = d.id;
            bool finite = true;
            for (int c = 0; c < 4; ++c) {
                s.corners[2 * c] = d.corners[c].x, s.corners[2 * c + 1] = d.corners[c].y;
                finite = finite && std::isfinite(d.corners[c].x) && std::isfinite(d.corners[c].y);
            }
            if (!finite) continue;
            s.edge = shortest_edge(s.corners);
            if (s.edge < D(o.min_edge_px)) continue;
            sights.push_back(s);
        }
        assign_copies(pass, o, sights);
        std::stable_sort(sights.begin(), sights.end(), [&](const Sight& a, const Sight& b) {
            const std::int64_t ta = pass.frames[a.frame].timestamp_ns, tb = pass.frames[b.frame].timestamp_ns;
            return segment[a.frame] != segment[b.frame] ? segment[a.frame] < segment[b.frame] : a.id != b.id ? a.id < b.id : a.copy != b.copy ? a.copy < b.copy : ta < tb;
        });
        p.sightings += static_cast<std::uint32_t>(sights.size());
        std::vector<Visit> mine;
        for (std::uint32_t i = 0; i < sights.size();) {
            std::uint32_t j = i + 1;
            while (j < sights.size() && sights[j].id == sights[i].id && sights[j].copy == sights[i].copy && segment[sights[j].frame] == segment[sights[i].frame] &&
                   static_cast<double>(pass.frames[sights[j].frame].timestamp_ns - pass.frames[sights[j - 1].frame].timestamp_ns) / 1e9 <= D(o.visit_gap_s))
                ++j;
            Visit v;
            v.pass = pi, v.segment = segment[sights[i].frame], v.id = sights[i].id;
            // the visit's time and path weighted as the solve weighs its sightings: by the marker's size in the image, squared
            double t = 0, l = 0, wsum = 0;
            for (std::uint32_t k = i; k < j; ++k) {
                v.sights.push_back(k);
                const double w = std::max(1e-6, sights[k].edge * sights[k].edge);
                t += w * static_cast<double>(pass.frames[sights[k].frame].timestamp_ns - pass.frames[sights[i].frame].timestamp_ns) / 1e9;
                l += w * travel[sights[k].frame];
                wsum += w;
            }
            v.t = static_cast<double>(pass.frames[sights[i].frame].timestamp_ns) / 1e9 + t / wsum, v.travel = l / wsum;
            if (j - i >= o.min_frames) mine.push_back(std::move(v));
            i = j;
        }
        for (Visit& v : mine) {
            const double span = travel[sights[v.sights.back()].frame] - travel[sights[v.sights.front()].frame];
            const double seconds = static_cast<double>(pass.frames[sights[v.sights.back()].frame].timestamp_ns - pass.frames[sights[v.sights.front()].frame].timestamp_ns) / 1e9;
            solve_visit(pass, sights, v, D(size_of(o, v.id)) / 2, std::max(0.005, D(o.drift) * span / std::max(seconds, 0.1)));
            v.sigma_m = std::max(v.sigma_m, 0.002);
            v.sigma_yaw = std::max(v.sigma_yaw, 0.05 * kPi / 180);
        }
        p.visits.insert(p.visits.end(), std::make_move_iterator(mine.begin()), std::make_move_iterator(mine.end()));
        p.sights.push_back(std::move(sights));
    }
    std::stable_sort(p.visits.begin(), p.visits.end(), [](const Visit& a, const Visit& b) { return a.segment != b.segment ? a.segment < b.segment : a.t < b.t; });
}

V3 position_of(const Visit& v) { return v.pose.t; }

// Visits of one id in one segment that cannot be the same print.
void find_duplicates(const std::vector<Visit>& visits, const MappingOptions& o, std::span<const MappingPass> passes, std::vector<MapIssue>& issues, std::vector<std::uint32_t>& ids,
                     std::vector<std::pair<std::size_t, std::size_t>>* pairs = nullptr) {
    for (std::size_t a = 0; a < visits.size(); ++a)
        for (std::size_t b = a + 1; b < visits.size() && visits[b].segment == visits[a].segment; ++b) {
            if (visits[b].id != visits[a].id || !visits[a].used || !visits[b].used) continue;
            const double apart = norm(position_of(visits[b]) - position_of(visits[a]));
            if (apart <= D(o.duplicate_m) + D(o.drift) * std::fabs(visits[b].travel - visits[a].travel)) continue;
            if (std::find(ids.begin(), ids.end(), visits[a].id) != ids.end()) continue;
            ids.push_back(visits[a].id);
            MapIssue i;
            i.kind = MapIssue::Kind::Duplicate;
            i.id = visits[a].id;
            i.metres = apart;
            i.at = vf(position_of(visits[a]));
            i.second = vf(position_of(visits[b]));
            i.pass = passes[visits[a].pass].name;
            issues.push_back(i);
            if (pairs != nullptr) pairs->emplace_back(a, b);
        }
}

// A segment's yaw from the route frame into its AR world, linear in time (ARCore's yaw drift).
struct SegmentYaw {
    double t0 = 0, y0 = 0, y1 = 0;  // seconds; radians; radians per second
    bool fixed = false;             // the gauge: y0 held at 0
    bool placed = false;
    [[nodiscard]] double at(double t) const { return y0 + y1 * (t - t0); }
};
V3 turn(double yaw, V3 v) { return mul(yaw_matrix(yaw), v); }
V3 turn_d(double yaw, V3 v) {
    double s = 0, c = 0;
    core::detmath::sincos(yaw, s, c);
    return {-s * v.x + c * v.z, 0, -c * v.x - s * v.z};
}

// Consecutive visits of a segment: the drift between them is a random walk of f per metre of the camera's path.
struct Edge {
    std::uint32_t va = 0, vb = 0;  // visits
    std::uint32_t a = 0, b = 0;    // their markers
    std::uint32_t seg = 0;
    double sigma = 0;
    bool used = true;
    V3 world;  // the second visit's place less the first's in their segment's AR world
};

// The segment's yaw parameters that best explain its edges for fixed marker places: Gauss-Newton on two parameters, a weak prior on the rate.
void fit_segment_yaw(SegmentYaw& sy, const std::vector<Edge>& edges, const std::vector<Visit>& visits, const std::vector<V3>& at, double rate_sigma) {
    for (int it = 0; it < 4; ++it) {
        double H[2][2] = {{0, 0}, {0, 1 / (rate_sigma * rate_sigma)}}, g[2] = {0, sy.y1 / (rate_sigma * rate_sigma)};
        for (const Edge& e : edges) {
            if (!e.used) continue;
            const Visit& A = visits[e.va];
            const Visit& B = visits[e.vb];
            const double ya = sy.at(A.t), yb = sy.at(B.t), w = 1 / (e.sigma * e.sigma);
            const V3 r = e.world - (turn(yb, at[e.b]) - turn(ya, at[e.a]));
            const V3 db = turn_d(yb, at[e.b]), da = turn_d(ya, at[e.a]);
            const V3 j0 = -1 * (db - da), j1 = -1 * ((B.t - sy.t0) * db - (A.t - sy.t0) * da);
            const double J[2][2] = {{j0.x, j1.x}, {j0.z, j1.z}}, rr[2] = {r.x, r.z};
            for (int k = 0; k < 2; ++k)
                for (int a = 0; a < 2; ++a) {
                    g[a] += w * J[k][a] * rr[k];
                    for (int b = 0; b < 2; ++b) H[a][b] += w * J[k][a] * J[k][b];
                }
        }
        if (sy.fixed) {
            if (!(H[1][1] > 0)) return;
            sy.y1 -= g[1] / H[1][1];
            continue;
        }
        double b[2] = {-g[0], -g[1]}, dx[2];
        H[0][0] += 1e-12, H[1][1] += 1e-12;
        if (!solve<2>(H, b, dx)) return;
        sy.y0 += dx[0], sy.y1 += dx[1];
    }
}

// The marker places for fixed segment yaws: linear least squares, x and z together (the yaws mix them), y apart; priors hold the gauge.
struct PlacePrior {
    std::uint32_t m = 0;
    V3 at;
    double w = 0;
};
bool solve_places(std::size_t n, const std::vector<Edge>& edges, const std::vector<Visit>& visits, const std::vector<SegmentYaw>& yaws, const std::vector<PlacePrior>& priors,
                  const std::vector<bool>& reached, std::vector<double>& hxz, std::vector<double>& hy, std::vector<V3>& at) {
    const std::size_t n2 = 2 * n;
    std::fill(hxz.begin(), hxz.end(), 0.0);
    std::fill(hy.begin(), hy.end(), 0.0);
    std::vector<double> bxz(n2, 0), by(n, 0);
    for (std::size_t i = 0; i < n; ++i)
        if (!reached[i]) hxz[(2 * i) * n2 + 2 * i] = hxz[(2 * i + 1) * n2 + 2 * i + 1] = hy[i * n + i] = 1;
    for (const Edge& e : edges) {
        if (!e.used) continue;
        const Visit& A = visits[e.va];
        const Visit& B = visits[e.vb];
        const SegmentYaw& sy = yaws[e.seg];
        double sa = 0, ca = 0, sb = 0, cb = 0;
        core::detmath::sincos(sy.at(A.t), sa, ca);
        core::detmath::sincos(sy.at(B.t), sb, cb);
        const double w = 1 / (e.sigma * e.sigma);
        const V3 d = e.world;
        // the model's rows over (x_a, z_a, x_b, z_b): -R_a p_a + R_b p_b
        const double rows[2][4] = {{-ca, -sa, cb, sb}, {sa, -ca, -sb, cb}};
        const std::size_t idx[4] = {2 * e.a, 2 * e.a + 1, 2 * e.b, 2 * e.b + 1};
        const double rhs[2] = {d.x, d.z};
        for (int k = 0; k < 2; ++k)
            for (int i = 0; i < 4; ++i) {
                bxz[idx[i]] += w * rows[k][i] * rhs[k];
                for (int j = 0; j < 4; ++j) hxz[idx[i] * n2 + idx[j]] += w * rows[k][i] * rows[k][j];
            }
        if (e.a != e.b) {
            hy[e.a * n + e.a] += w, hy[e.b * n + e.b] += w, hy[e.a * n + e.b] -= w, hy[e.b * n + e.a] -= w;
            by[e.a] -= w * d.y, by[e.b] += w * d.y;
        }
    }
    for (const PlacePrior& q : priors) {
        hxz[(2 * q.m) * n2 + 2 * q.m] += q.w, hxz[(2 * q.m + 1) * n2 + 2 * q.m + 1] += q.w, hy[q.m * n + q.m] += q.w;
        bxz[2 * q.m] += q.w * q.at.x, bxz[2 * q.m + 1] += q.w * q.at.z, by[q.m] += q.w * q.at.y;
    }
    if (!cholesky(hxz, n2) || !cholesky(hy, n)) return false;
    cholesky_solve(hxz, n2, bxz);
    cholesky_solve(hy, n, by);
    for (std::size_t i = 0; i < n; ++i) at[i] = {bxz[2 * i], by[i], bxz[2 * i + 1]};
    return true;
}

double edge_miss(const Edge& e, const std::vector<Visit>& visits, const std::vector<SegmentYaw>& yaws, const std::vector<V3>& at) {
    const Visit& A = visits[e.va];
    const Visit& B = visits[e.vb];
    const SegmentYaw& sy = yaws[e.seg];
    return norm(e.world - (turn(sy.at(B.t), at[e.b]) - turn(sy.at(A.t), at[e.a])));
}

}  // namespace

std::string_view issue_name(MapIssue::Kind kind) noexcept {
    switch (kind) {
        case MapIssue::Kind::Duplicate: return "duplicate";
        case MapIssue::Kind::Moved: return "moved";
        case MapIssue::Kind::Inconsistent: return "inconsistent";
        case MapIssue::Kind::Unknown: return "unknown";
        case MapIssue::Kind::Unseen: return "unseen";
        case MapIssue::Kind::Unconnected: return "unconnected";
    }
    return "?";
}

bool usable(const Frame& f) { return f.tracking == TrackingState::Tracking && (f.sensor.present & kSensorPose) != 0 && f.intrinsics.fx > 0 && f.intrinsics.fy > 0; }

MappingPass mapping_pass(const Recording& r, std::string name) {
    MappingPass p;
    p.name = std::move(name);
    for (const RecordedFrame& f : r.frames) {
        const Frame& fr = f.frame;
        p.frames.push_back({fr.timestamp_ns, fr.sensor.physical, fr.intrinsics, usable(fr)});
        p.detections.insert(p.detections.end(), f.detections.begin(), f.detections.end());
    }
    return p;
}

Status read_mapping_pass(std::string_view path, MappingPass& out, std::string& error) {
    out = {};
    out.name = std::string(path);
    RecordingReader reader;
    if (const Status s = reader.open(path, error); s != Status::Ok) return s;
    for (;;) {
        RecordKind kind = RecordKind::End;
        if (const Status s = reader.next(kind, error); s != Status::Ok) return s;
        if (kind == RecordKind::End) break;
        if (kind == RecordKind::Frame) {
            const Frame& fr = reader.frame().frame;
            out.frames.push_back({fr.timestamp_ns, fr.sensor.physical, fr.intrinsics, usable(fr)});
        } else if (kind == RecordKind::Detections) {
            const std::span<const Detection> d = reader.detections();
            out.detections.insert(out.detections.end(), d.begin(), d.end());
        }
    }
    return Status::Ok;
}

Alignment fit_alignment(std::span<const Vec3> from, std::span<const Vec3> to) noexcept {
    const std::size_t n = std::min(from.size(), to.size());
    if (n == 0) return {};
    V3 cf, ct;
    for (std::size_t i = 0; i < n; ++i) cf = cf + vd(from[i]), ct = ct + vd(to[i]);
    cf = (1.0 / static_cast<double>(n)) * cf, ct = (1.0 / static_cast<double>(n)) * ct;
    double c = 0, s = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const V3 m = vd(from[i]) - cf, g = vd(to[i]) - ct;
        c += g.x * m.x + g.z * m.z;
        s += g.x * m.z - g.z * m.x;
    }
    const double yaw = n > 1 ? core::detmath::atan2(s, c) : 0;
    const V3 t = ct - mul(yaw_matrix(yaw), cf);
    return {yaw, t.x, t.y, t.z};
}

Status build_marker_map(std::span<const MappingPass> passes, const MappingOptions& o, MapBuildResult& out, std::string& error) {
    out = {};
    std::int64_t t0 = platform::monotonic_ns();
    Prepared p;
    prepare(passes, o, p);
    out.passes = static_cast<std::uint32_t>(passes.size());
    out.segments = p.segments;
    out.sightings = p.sightings;
    std::vector<std::uint32_t> dup;
    std::vector<std::pair<std::size_t, std::size_t>> dup_visits;
    find_duplicates(p.visits, o, passes, out.issues, dup, &dup_visits);
    for (Visit& v : p.visits) v.used = v.used && std::find(dup.begin(), dup.end(), v.id) == dup.end();
    std::vector<std::uint32_t> ids;
    for (const Visit& v : p.visits)
        if (v.used) ids.push_back(v.id);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    const std::size_t n = ids.size();
    if (n == 0) { error = "no marker was seen in enough frames to map"; return Status::InvalidArgument; }
    if (n > kMaxMapMarkers) { error = "the passes show " + std::to_string(n) + " marker ids; a map holds " + std::to_string(kMaxMapMarkers) + " at most"; return Status::InvalidArgument; }
    auto index = [&](std::uint32_t id) { return static_cast<std::uint32_t>(std::lower_bound(ids.begin(), ids.end(), id) - ids.begin()); };
    for (const Visit& v : p.visits) out.visits += v.used ? 1u : 0u;
    out.visits_ns = platform::monotonic_ns() - t0;
    t0 = platform::monotonic_ns();
    const double f = D(o.drift), rate = std::max(1e-6, D(o.yaw_rate_deg) * kPi / 180);
    std::vector<Edge> edges;
    std::uint32_t prev = UINT32_MAX;
    for (std::uint32_t i = 0; i < p.visits.size(); ++i) {
        const Visit& v = p.visits[i];
        if (!v.used) continue;
        if (prev != UINT32_MAX && p.visits[prev].segment == v.segment) {
            const Visit& a = p.visits[prev];
            const double d = std::fabs(v.travel - a.travel);
            edges.push_back({prev, i, index(a.id), index(v.id), v.segment, std::sqrt(a.sigma_m * a.sigma_m + v.sigma_m * v.sigma_m + (f * d) * (f * d)), true, v.pose.t - a.pose.t});
        }
        prev = i;
    }
    std::vector<SegmentYaw> yaws(p.segments);
    for (const Visit& v : p.visits)
        if (v.used && !yaws[v.segment].placed && yaws[v.segment].t0 == 0) yaws[v.segment].t0 = v.t;
    std::vector<V3> at(n);
    std::vector<bool> placed(n, false), framed(n, false);
    std::vector<M3> frame_r(n);
    std::vector<PlacePrior> priors;
    // the gauge and the start: the frame map's markers, else the first visit's segment unturned
    if (o.frame != nullptr) {
        for (const MapMarker& mm : o.frame->markers) {
            if (!std::binary_search(ids.begin(), ids.end(), mm.id)) continue;
            const double sp = std::max(1e-4, D(mm.sigma_position));
            priors.push_back({index(mm.id), vd(mm.pose.position), 1 / (sp * sp)});
            at[index(mm.id)] = vd(mm.pose.position), placed[index(mm.id)] = true;
            frame_r[index(mm.id)] = from_quat(mm.pose.rotation), framed[index(mm.id)] = true;
        }
        if (priors.empty()) { error = "no marker of the frame map was seen"; return Status::InvalidArgument; }
    } else {
        for (const Visit& v : p.visits)
            if (v.used) {
                priors.push_back({index(v.id), v.pose.t, kGauge});
                SegmentYaw& sy = yaws[v.segment];
                sy.fixed = sy.placed = true;
                sy.t0 = v.t;
                for (const Visit& w : p.visits)
                    if (w.used && w.segment == v.segment && !placed[index(w.id)]) at[index(w.id)] = w.pose.t, placed[index(w.id)] = true;
                break;
            }
    }
    // every other segment turned onto the markers placed so far: two or more by their places, one by its orientation
    for (bool grew = true; grew;) {
        grew = false;
        for (std::uint32_t s = 0; s < p.segments; ++s) {
            if (yaws[s].placed) continue;
            std::vector<Vec3> from, to;
            const Visit* single = nullptr;
            for (const Visit& v : p.visits)
                if (v.used && v.segment == s && placed[index(v.id)]) {
                    bool again = false;
                    for (const Vec3& q : from) again = again || (q.x == vf(at[index(v.id)]).x && q.z == vf(at[index(v.id)]).z);
                    if (again) continue;
                    from.push_back(vf(at[index(v.id)])), to.push_back(vf(v.pose.t)), single = &v;
                }
            if (from.empty()) continue;
            double yaw = 0;
            if (from.size() >= 2) yaw = fit_alignment(from, to).yaw;
            else if (framed[index(single->id)]) yaw = wrap(yaw_of(single->pose.r) - yaw_of(frame_r[index(single->id)]));
            else {
                for (const Visit& v : p.visits)
                    if (v.used && v.segment != s && v.id == single->id && yaws[v.segment].placed) {
                        yaw = wrap(yaw_of(single->pose.r) - yaw_of(v.pose.r) + yaws[v.segment].at(v.t));
                        break;
                    }
            }
            yaws[s].y0 = yaw, yaws[s].placed = true, grew = true;
            V3 shift;
            for (std::size_t i = 0; i < from.size(); ++i) shift = shift + (1.0 / static_cast<double>(from.size())) * (vd(to[i]) - turn(yaw, vd(from[i])));
            for (const Visit& v : p.visits)
                if (v.used && v.segment == s && !placed[index(v.id)]) at[index(v.id)] = mul_t(yaw_matrix(yaw), v.pose.t - shift), placed[index(v.id)] = true;
        }
    }
    std::vector<bool> reached(n, false);
    for (std::size_t i = 0; i < n; ++i) reached[i] = placed[i];
    for (Edge& e : edges) e.used = yaws[e.seg].placed;
    std::vector<double> hxz(4 * n * n), hy(n * n);
    out.matrix_bytes = static_cast<std::uint64_t>((hxz.size() + hy.size()) * sizeof(double));
    for (std::uint32_t round = 0;; ++round) {
        // alternate: places for the yaws, yaws for the places, until both settle
        // markers no used edge links to a prior any more drop out of the solve and are named unconnected below
        std::vector<bool> linked(n, false);
        for (const PlacePrior& pr : priors) linked[pr.m] = true;
        for (bool grew = true; grew;) {
            grew = false;
            for (const Edge& e : edges)
                if (e.used && linked[e.a] != linked[e.b]) linked[e.a] = linked[e.b] = true, grew = true;
        }
        for (std::size_t i = 0; i < n; ++i) reached[i] = reached[i] && linked[i];
        bool settled = false;
        double last_move = 0;
        for (int inner = 0; inner < 200 && !settled; ++inner) {
            if (!solve_places(n, edges, p.visits, yaws, priors, reached, hxz, hy, at)) { error = "the marker graph is singular"; return Status::InvalidArgument; }
            double moved = 0;
            for (std::uint32_t s = 0; s < p.segments; ++s) {
                if (!yaws[s].placed) continue;
                std::vector<Edge> mine;
                for (const Edge& e : edges)
                    if (e.used && e.seg == s) mine.push_back(e);
                const double before = yaws[s].y0, before1 = yaws[s].y1;
                fit_segment_yaw(yaws[s], mine, p.visits, at, rate);
                moved = std::max(moved, std::fabs(yaws[s].y0 - before) + 30 * std::fabs(yaws[s].y1 - before1));
            }
            settled = moved < 1e-9, last_move = moved;
        }
        if (last_move > 1e-6) core::emit(core::Severity::Warning, "ar", "map build: the yaws still moved " + std::to_string(last_move * 180 / kPi) + " degrees after 200 alternations");
        double worst = 0, sum = 0;
        std::size_t worst_at = edges.size(), used = 0;
        for (std::size_t i = 0; i < edges.size(); ++i) {
            if (!edges[i].used) continue;
            const double m = edge_miss(edges[i], p.visits, yaws, at), s = m / edges[i].sigma;
            sum += s * s, ++used;
            if (s > 4 && m > D(o.outlier_m) && s > worst) worst = s, worst_at = i;
        }
        out.edge_rms = used > 0 ? std::sqrt(sum / static_cast<double>(used)) : 0;
        out.edges = static_cast<std::uint32_t>(used);
        if (worst_at != edges.size() && round >= 16) core::emit(core::Severity::Warning, "ar", "map build: edges beyond 4 sigmas remain after 16 removals");
        if (worst_at == edges.size() || round >= 16) break;
        Edge& e = edges[worst_at];
        MapIssue issue;
        issue.kind = MapIssue::Kind::Inconsistent;
        issue.id = ids[e.a], issue.other = ids[e.b];
        issue.metres = edge_miss(e, p.visits, yaws, at);
        issue.at = vf(at[e.b]);
        issue.pass = passes[p.visits[e.va].pass].name;
        out.issues.push_back(issue);
        e.used = false;
        ++out.edges_removed;
    }
    out.graph_ns = platform::monotonic_ns() - t0;
    t0 = platform::monotonic_ns();
    // a frame's camera into the route frame: its segment's yaw and the shift its visit's marker gives at its time (the drift velocity moves it)
    auto camera = [&](const Visit& v, double t, const Pose& sensor) {
        const double y = yaws[v.segment].at(t);
        const V3 shift = v.pose.t + (t - v.t) * v.pose.u - turn(y, at[index(v.id)]);
        return Pose{vf(mul_t(yaw_matrix(y), vd(sensor.position) - shift)), to_quat(mul(yaw_matrix(-y), from_quat(sensor.rotation)))};
    };
    std::vector<std::vector<const Visit*>> visits_of(n);
    std::vector<const Visit*> best(n, nullptr);
    for (const Visit& v : p.visits) {
        const std::uint32_t m = index(v.id);
        if (!v.used || !reached[m] || !yaws[v.segment].placed) continue;
        if (best[m] == nullptr || v.sights.size() > best[m]->sights.size()) best[m] = &v;
        visits_of[m].push_back(&v);
    }
    auto cams_of = [&](std::size_t m) {
        std::vector<Cam> cams;
        for (const Visit* v : visits_of[m])
            for (const std::uint32_t si : v->sights) {
                const Sight& s = p.sights[v->pass][si];
                const MappingFrame& fr = passes[v->pass].frames[s.frame];
                cams.push_back(cam_of(camera(*v, static_cast<double>(fr.timestamp_ns) / 1e9, fr.sensor), fr.intrinsics, s.corners));
            }
        return cams;
    };
    // the corner adjustment: each marker against the corners of all its visits in the route frame
    std::vector<Pose6> pose(n);
    std::vector<double> sm(n, 0), sy(n, 0);
    for (std::size_t m = 0; m < n; ++m) {
        if (best[m] == nullptr) continue;
        pose[m] = {mul(yaw_matrix(-yaws[best[m]->segment].at(best[m]->t)), best[m]->pose.r), at[m], {}};
        sm[m] = best[m]->sigma_m, sy[m] = best[m]->sigma_yaw;
        if (!o.refine) continue;
        const Fit6 fit = adjust<6>(cams_of(m), pose[m], D(size_of(o, ids[m])) / 2, 20);
        if (fit.ok) pose[m] = fit.pose, sm[m] = fit.sigma_m, sy[m] = fit.sigma_yaw;
    }
    double corner_sq = 0;
    std::uint64_t corner_n = 0;
    for (std::size_t m = 0; m < n; ++m) {
        if (!reached[m] || best[m] == nullptr) {
            MapIssue issue;
            issue.kind = MapIssue::Kind::Unconnected;
            issue.id = ids[m];
            out.issues.push_back(issue);
            continue;
        }
        const std::vector<Cam> cams = cams_of(m);
        corner_sq += cost(cams, pose[m], D(size_of(o, ids[m])) / 2, false), corner_n += 8 * cams.size();
        // the graph's own misses at the marker widen its sigma
        double em = 0;
        std::uint32_t ne = 0;
        for (const Edge& e : edges)
            if (e.used && e.a != e.b && (e.a == m || e.b == m)) {
                const double r = edge_miss(e, p.visits, yaws, at);
                em += r * r, ++ne;
            }
        const double s_m = ne > 0 ? std::sqrt(sm[m] * sm[m] + em / ne) : sm[m];
        MapMarker mm;
        mm.id = ids[m];
        mm.size = size_of(o, ids[m]);
        mm.pose = {vf(pose[m].t), to_quat(pose[m].r)};
        mm.sigma_position = static_cast<float>(std::max(0.002, s_m));
        mm.sigma_yaw = static_cast<float>(std::max(0.05, sy[m] * 180 / kPi));
        out.map.markers.push_back(mm);
    }
    out.corner_rms_px = corner_n > 0 ? std::sqrt(corner_sq / static_cast<double>(corner_n)) : 0;
    // both prints of a duplicate into the route frame by the shift of the segment's nearest placed visit; an unplaced segment keeps its AR world
    std::size_t k = 0;
    for (MapIssue& issue : out.issues) {
        if (issue.kind != MapIssue::Kind::Duplicate || k >= dup_visits.size()) continue;
        const auto [a, b] = dup_visits[k++];
        auto into = [&](const Visit& d) {
            const Visit* near = nullptr;
            for (const Visit& v : p.visits)
                if (v.used && v.segment == d.segment && reached[index(v.id)] && (near == nullptr || std::fabs(v.t - d.t) < std::fabs(near->t - d.t))) near = &v;
            if (near == nullptr || !yaws[d.segment].placed) return vf(d.pose.t);
            const V3 shift = near->pose.t + (d.t - near->t) * near->pose.u - turn(yaws[d.segment].at(near->t), at[index(near->id)]);
            return vf(mul_t(yaw_matrix(yaws[d.segment].at(d.t)), d.pose.t - shift));
        };
        issue.at = into(p.visits[a]), issue.second = into(p.visits[b]);
    }
    out.refine_ns = platform::monotonic_ns() - t0;
    return Status::Ok;
}

Status check_marker_map(const MarkerMap& map, std::span<const MappingPass> passes, const MappingOptions& o, MapCheckResult& out, std::string& error) {
    out = {};
    if (map.markers.empty()) { error = "the map has no marker"; return Status::InvalidArgument; }
    MappingOptions mo = o;
    mo.sizes.clear();
    for (const MapMarker& m : map.markers) mo.sizes.push_back({m.id, m.size, {}});
    Prepared p;
    prepare(passes, mo, p);
    std::vector<std::uint32_t> dup;
    find_duplicates(p.visits, mo, passes, out.issues, dup);
    std::vector<std::uint32_t> seen, unknown;
    for (const Visit& v : p.visits) {
        if (!v.used) continue;
        ++out.visits;
        if (map.find(v.id) == nullptr) {
            if (std::find(unknown.begin(), unknown.end(), v.id) == unknown.end()) unknown.push_back(v.id);
        } else if (std::find(seen.begin(), seen.end(), v.id) == seen.end()) {
            seen.push_back(v.id);
        }
    }
    out.markers_seen = static_cast<std::uint32_t>(seen.size());
    const double f = D(o.drift), rate = std::max(1e-6, D(o.yaw_rate_deg) * kPi / 180);
    std::vector<double> agree;
    // per tracking segment: the segment's yaw and a drift chain of its shift at each visit, the markers held at their map places
    for (std::size_t s0 = 0; s0 < p.visits.size();) {
        std::size_t s1 = s0;
        while (s1 < p.visits.size() && p.visits[s1].segment == p.visits[s0].segment) ++s1;
        std::vector<const Visit*> vs;
        for (std::size_t i = s0; i < s1; ++i)
            if (p.visits[i].used && map.find(p.visits[i].id) != nullptr) vs.push_back(&p.visits[i]);
        s0 = s1;
        const std::size_t k = vs.size();
        if (k == 0) continue;
        std::vector<V3> m(k), shift(k);
        std::vector<double> s_m(k), chain(k > 0 ? k - 1 : 0);
        std::vector<bool> keep(k, true);
        std::vector<Vec3> from, to;
        std::vector<std::uint32_t> fitted;
        std::size_t first = k;
        for (std::size_t i = 0; i < k; ++i) {
            const MapMarker* mk = map.find(vs[i]->id);
            m[i] = vd(mk->pose.position);
            s_m[i] = std::sqrt(vs[i]->sigma_m * vs[i]->sigma_m + D(mk->sigma_position) * D(mk->sigma_position));
            keep[i] = std::find(dup.begin(), dup.end(), vs[i]->id) == dup.end();
            if (keep[i] && std::find(fitted.begin(), fitted.end(), vs[i]->id) == fitted.end())
                from.push_back(mk->pose.position), to.push_back(vf(vs[i]->pose.t)), fitted.push_back(vs[i]->id), first = first == k ? i : first;
            if (i + 1 < k) chain[i] = f * std::fabs(vs[i + 1]->travel - vs[i]->travel) + 1e-4;
        }
        SegmentYaw sy;
        sy.t0 = vs[0]->t;
        if (from.size() >= 2) sy.y0 = fit_alignment(from, to).yaw;
        else {
            const std::size_t i = first == k ? 0 : first;
            sy.y0 = wrap(yaw_of(vs[i]->pose.r) - yaw_of(from_quat(map.find(vs[i]->id)->pose.rotation)));
        }
        auto smooth = [&]() {
            for (int round = 0; round < 30; ++round) {
                for (int axis = 0; axis < 3; ++axis) {
                    std::vector<double> dd(k, 0), ee(k > 0 ? k - 1 : 0, 0), bb(k, 0);
                    for (std::size_t i = 0; i < k; ++i)
                        if (keep[i]) {
                            const V3 z = vs[i]->pose.t - turn(sy.at(vs[i]->t), m[i]);
                            dd[i] += 1 / (s_m[i] * s_m[i]), bb[i] += (axis == 0 ? z.x : axis == 1 ? z.y : z.z) / (s_m[i] * s_m[i]);
                        }
                    for (std::size_t i = 0; i + 1 < k; ++i) {
                        const double w = 1 / (chain[i] * chain[i]);
                        dd[i] += w, dd[i + 1] += w, ee[i] -= w;
                    }
                    if (!tridiagonal(dd, ee, bb)) return false;
                    for (std::size_t i = 0; i < k; ++i) (axis == 0 ? shift[i].x : axis == 1 ? shift[i].y : shift[i].z) = bb[i];
                }
                // the yaw for these shifts
                const double y0 = sy.y0, y1 = sy.y1;
                for (int it = 0; it < 3; ++it) {
                    double H[2][2] = {{1e-12, 0}, {0, 1 / (rate * rate)}}, g[2] = {0, sy.y1 / (rate * rate)}, dx[2];
                    for (std::size_t i = 0; i < k; ++i) {
                        if (!keep[i]) continue;
                        const double y = sy.at(vs[i]->t), w = 1 / (s_m[i] * s_m[i]);
                        const V3 r = vs[i]->pose.t - shift[i] - turn(y, m[i]), d = turn_d(y, m[i]);
                        const double J[2][2] = {{-d.x, -d.x * (vs[i]->t - sy.t0)}, {-d.z, -d.z * (vs[i]->t - sy.t0)}}, rr[2] = {r.x, r.z};
                        for (int c = 0; c < 2; ++c)
                            for (int a = 0; a < 2; ++a) {
                                g[a] += w * J[c][a] * rr[c];
                                for (int b = 0; b < 2; ++b) H[a][b] += w * J[c][a] * J[c][b];
                            }
                    }
                    double b[2] = {-g[0], -g[1]};
                    if (!solve<2>(H, b, dx)) break;
                    sy.y0 += dx[0], sy.y1 += dx[1];
                }
                if (std::fabs(sy.y0 - y0) + 30 * std::fabs(sy.y1 - y1) < 1e-10) break;
            }
            return true;
        };
        if (!smooth()) continue;
        auto miss = [&](std::size_t i) { return norm(vs[i]->pose.t - shift[i] - turn(sy.at(vs[i]->t), m[i])); };
        // of the visits beyond 4 sigmas and the tolerance, the one whose removal leaves the others agreeing best goes; then again
        auto spread = [&]() {
            double c = 0;
            for (std::size_t i = 0; i < k; ++i)
                if (keep[i]) c += (miss(i) / s_m[i]) * (miss(i) / s_m[i]);
            return c;
        };
        for (int round = 0; round < 64; ++round) {
            std::vector<std::size_t> suspects;
            for (std::size_t i = 0; i < k; ++i)
                if (keep[i] && miss(i) / s_m[i] > 4 && miss(i) > D(o.outlier_m)) suspects.push_back(i);
            if (suspects.empty()) break;
            const SegmentYaw kept_yaw = sy;
            const std::vector<V3> kept_shift = shift;
            double best = 0;
            std::size_t at = k;
            for (const std::size_t i : suspects) {
                keep[i] = false;
                if (smooth()) {
                    const double c = spread();
                    if (at == k || c < best) best = c, at = i;
                }
                keep[i] = true;
                sy = kept_yaw, shift = kept_shift;
            }
            if (at == k) break;
            keep[at] = false;
            if (!smooth()) break;
        }
        for (std::size_t i = 0; i < k; ++i) {
            const double em = miss(i);
            const double y = sy.at(vs[i]->t);
            const V3 in_route = mul_t(yaw_matrix(y), vs[i]->pose.t - shift[i]);
            const double ey = std::fabs(wrap(yaw_of(vs[i]->pose.r) - y - yaw_of(from_quat(map.find(vs[i]->id)->pose.rotation)))) * 180 / kPi;
            // a visit in its place but turned against its map yaw (a post turned on site) is as wrong as one moved
            const double sigma_deg = std::sqrt(vs[i]->sigma_yaw * vs[i]->sigma_yaw * (180 / kPi) * (180 / kPi) + D(map.find(vs[i]->id)->sigma_yaw) * D(map.find(vs[i]->id)->sigma_yaw));
            const bool turned = keep[i] && ey > D(o.outlier_deg) && ey > 4 * sigma_deg;
            if (keep[i] && !turned) {
                agree.push_back(em);
                continue;
            }
            if (std::find(dup.begin(), dup.end(), vs[i]->id) != dup.end()) {
                for (MapIssue& issue : out.issues)
                    if (issue.kind == MapIssue::Kind::Duplicate && issue.id == vs[i]->id && issue.pass == passes[vs[i]->pass].name) {
                        // both prints in the route frame: the one at the map's place first
                        if (em <= 4 * D(o.outlier_m)) issue.at = vf(in_route);
                        else issue.second = vf(in_route);
                    }
                continue;
            }
            bool again = false;
            for (MapIssue& x : out.issues)
                if (x.kind == MapIssue::Kind::Moved && x.id == vs[i]->id && x.pass == passes[vs[i]->pass].name) again = true, x.metres = std::max(x.metres, em), x.degrees = std::max(x.degrees, ey);
            if (again) continue;
            MapIssue issue;
            issue.kind = MapIssue::Kind::Moved;
            issue.id = vs[i]->id;
            issue.metres = em;
            issue.degrees = ey;
            issue.at = vf(in_route);
            issue.pass = passes[vs[i]->pass].name;
            out.issues.push_back(issue);
        }
    }
    out.agreement_m = quantiles(agree);
    std::sort(unknown.begin(), unknown.end());
    for (const std::uint32_t id : unknown) {
        MapIssue issue;
        issue.kind = MapIssue::Kind::Unknown;
        issue.id = id;
        out.issues.push_back(issue);
    }
    for (const MapMarker& mk : map.markers)
        if (std::find(seen.begin(), seen.end(), mk.id) == seen.end()) {
            MapIssue issue;
            issue.kind = MapIssue::Kind::Unseen;
            issue.id = mk.id;
            out.issues.push_back(issue);
        }
    return Status::Ok;
}

MapAccuracy compare_maps(const MarkerMap& built, const MarkerMap& truth, float near_m) {
    MapAccuracy a;
    std::vector<const MapMarker*> b, t;
    for (const MapMarker& m : truth.markers)
        if (const MapMarker* x = built.find(m.id); x != nullptr) b.push_back(x), t.push_back(&m);
    a.markers = static_cast<std::uint32_t>(b.size());
    std::vector<Vec3> from, to;
    for (std::size_t i = 0; i < b.size(); ++i) from.push_back(t[i]->pose.position), to.push_back(b[i]->pose.position);
    a.fit = fit_alignment(from, to);
    const M3 ry = yaw_matrix(a.fit.yaw);
    const V3 shift{a.fit.x, a.fit.y, a.fit.z};
    std::vector<double> pc, yd, pp, py, far;
    std::vector<M3> rb(b.size()), rt(b.size());
    for (std::size_t i = 0; i < b.size(); ++i) {
        rb[i] = from_quat(b[i]->pose.rotation), rt[i] = mul(ry, from_quat(t[i]->pose.rotation));
        pc.push_back(norm(vd(b[i]->pose.position) - (mul(ry, vd(t[i]->pose.position)) + shift)) * 100);
        // the angle between the marker normals' ground directions
        yd.push_back(std::fabs(wrap(yaw_of(rb[i]) - yaw_of(rt[i]))) * 180 / kPi);
    }
    for (std::size_t i = 0; i < b.size(); ++i)
        for (std::size_t j = i + 1; j < b.size(); ++j) {
            const V3 db = vd(b[j]->pose.position) - vd(b[i]->pose.position), dt = mul(ry, vd(t[j]->pose.position) - vd(t[i]->pose.position));
            const double dist = norm(dt);
            if (dist <= D(near_m)) {
                pp.push_back(norm(db - dt) * 100);
                py.push_back(std::fabs(wrap((yaw_of(rb[j]) - yaw_of(rb[i])) - (yaw_of(rt[j]) - yaw_of(rt[i])))) * 180 / kPi);
            } else {
                far.push_back(norm(db - dt) * 100 / dist);
            }
        }
    a.position_cm = quantiles(pc), a.yaw_deg = quantiles(yd), a.pair_cm = quantiles(pp), a.pair_deg = quantiles(py), a.far_cm_per_m = quantiles(far);
    return a;
}

}  // namespace jage::ar
