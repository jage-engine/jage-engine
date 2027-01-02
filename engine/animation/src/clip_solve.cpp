#include "jage/animation/clip_solve.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "body.hpp"
#include "limb.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation {
namespace {
using detail::Body;
using detail::Limb;
using core::json::Array;
using core::json::Object;
using core::json::Value;
namespace dm = core::detmath;

constexpr double kRad = 57.29577951308232;
[[nodiscard]] std::size_t ix(int v) noexcept { return static_cast<std::size_t>(v); }

struct D3 { double x = 0, y = 0, z = 0; };
struct D4 { double x = 0, y = 0, z = 0, w = 1; };
D3 operator+(D3 a, D3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3 operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3 operator*(D3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
D3 cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double size(D3 a) { return std::sqrt(dot(a, a)); }
D3 unit(D3 a, D3 otherwise) { const double l = size(a); return l > 1e-9 ? a * (1 / l) : otherwise; }
D3 wide(Vec3 v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
Vec3 narrow(D3 v) { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
D4 unit(D4 q) { const double l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w); return l > 1e-12 ? D4{q.x / l, q.y / l, q.z / l, q.w / l} : D4{}; }
D4 wide(Quat q) { return unit(D4{static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z), static_cast<double>(q.w)}); }
Quat narrow(D4 q) { return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w)}; }
D4 operator*(D4 a, D4 b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
D4 conj(D4 q) { return {-q.x, -q.y, -q.z, q.w}; }
D3 turn(D4 q, D3 v) { const D3 u{q.x, q.y, q.z}, t = cross(u, v) * 2; return v + t * q.w + cross(u, t); }
D4 mix(D4 a, D4 b, double t) {
    const double s = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -t : t, r = 1 - t;
    return unit(D4{a.x * r + b.x * s, a.y * r + b.y * s, a.z * r + b.z * s, a.w * r + b.w * s});
}
D4 exp_of(D3 v) {
    const double a = size(v);
    if (a < 1e-9) return unit(D4{v.x / 2, v.y / 2, v.z / 2, 1});
    double s = 0, c = 1;
    dm::sincos(a / 2, s, c);
    return {v.x / a * s, v.y / a * s, v.z / a * s, c};
}
D3 log_of(D4 q) {
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    const D3 v{q.x, q.y, q.z};
    const double s = size(v);
    return s < 1e-9 ? v * 2 : v * (2 * dm::atan2(s, q.w) / s);
}
// how a change of the turn vector `v` turns the bone, in the bone's own frame
D3 right_jacobian(D3 v, D3 e) {
    const double a = size(v);
    if (a < 1e-6) return e - cross(v, e) * 0.5;
    double s = 0, c = 1;
    dm::sincos(a, s, c);
    const D3 ve = cross(v, e);
    return e - ve * ((1 - c) / (a * a)) + cross(v, ve) * ((a - s) / (a * a * a));
}
// the uniform cubic B-spline about zero
double spline(double u) {
    u = std::fabs(u);
    if (u >= 2) return 0;
    if (u >= 1) { const double r = 2 - u; return r * r * r / 6; }
    return 2.0 / 3 - u * u + u * u * u / 2;
}

// one at zero and none from one on, level at both ends
double fall(double u) { u = std::clamp(u, 0.0, 1.0); return 1 - u * u * u * (10 - 15 * u + 6 * u * u); }

struct Entry { int key = 0; double w = 0; };
struct JointRule {
    std::string slot, kind;
    int bone = -1;
    bool travel = false;           // the hips' place in their parent's frame
    bool hinge = false;
    D3 axis;                       // of a hinge, in the bone's frame
    int stride = 1;                // samples between two keys of the written curve
    double value = 1, rate = 1, bend = 1;  // what a change, its speed and its acceleration weigh one at
    double limit = 0;              // the farthest turn from rest, 0 for none
    double flex_low = -10, flex_high = 10;
    double turn = 0;               // radians a second the joint may reach, 0 for none
    std::vector<char> below;       // per bone: moved by this joint
    [[nodiscard]] int parts() const noexcept { return hinge ? 1 : 3; }
    [[nodiscard]] D3 direction(int part) const noexcept { return hinge ? axis : D3{part == 0 ? 1.0 : 0.0, part == 1 ? 1.0 : 0.0, part == 2 ? 1.0 : 0.0}; }
};
struct Joint : JointRule {
    std::vector<D3> change;        // per key of the written curve
    std::vector<D4> base;
    std::vector<double> flex;      // a hinge's angle in the base
    // the pass: its splines, and per key those in force
    std::vector<double> centre;
    std::vector<int> index;        // of a spline's first unknown
    double spacing = 0;
    std::vector<std::vector<Entry>> at;
};
struct Aim {
    std::size_t contact = 0;
    const Limb* limb = nullptr;
    D3 local;
    int carrier = -1;              // the bone a load rides on, -1 for a place on the ground
    D3 place, want;
    D3 gone;                       // the way at the contact's middle, for a place that follows the share of it
    double loose = 0;              // metres the place may move at a weight of one, 0 for not at all
    int unknown = -1;
    double ease = 1;               // of a contact that cannot be met
    bool given = false;            // it stands where the limb reached to
    D3 shift;                      // and that far from the place it was to have, a load's in the carrier's frame
    D3 across;                     // a foot's side in its bone's frame
};
// a contact with what it holds per sample, from sample `from` on
struct Goal : Aim {
    int from = 0;
    std::vector<signed char> lap;  // -1 for not in force
    std::vector<D3> offset;        // in the carrier's frame
    std::vector<D4> hold;
    std::vector<D3> stood;         // in force: where the part is on the ground before the solve
    std::vector<double> level;     // the height of a foot's side: how far it is tipped
    [[nodiscard]] int end() const noexcept { return from + static_cast<int>(lap.size()); }
    [[nodiscard]] int lap_at(int n) const noexcept { return n < from || n >= end() ? -1 : lap[ix(n - from)]; }
};

// the lower triangle of a symmetric matrix by rows, each from its first entry on
struct Skyline {
    std::vector<int> first;
    std::vector<std::size_t> start;
    std::vector<double> v;
    void shape(const std::vector<int>& from) {
        first = from;
        start.assign(first.size() + 1, 0);
        for (std::size_t i = 0; i < first.size(); ++i) start[i + 1] = start[i] + i - ix(first[i]) + 1;
        v.assign(start.back(), 0.0);
    }
    double& at(int i, int j) { return v[start[ix(i)] + ix(j - first[ix(i)])]; }
    // Cholesky in place; false when a pivot is not positive
    bool factor() {
        const int n = static_cast<int>(first.size());
        for (int i = 0; i < n; ++i) {
            double* ri = v.data() + start[ix(i)];
            const int fi = first[ix(i)];
            for (int j = fi; j < i; ++j) {
                const double* rj = v.data() + start[ix(j)];
                const int fj = first[ix(j)], f = std::max(fi, fj);
                ri[j - fi] = (ri[j - fi] - sum(ri + (f - fi), rj + (f - fj), j - f)) / rj[j - fj];
            }
            const double d = ri[i - fi] - sum(ri, ri, i - fi);
            if (!(d > 0)) return false;
            ri[i - fi] = std::sqrt(d);
        }
        return true;
    }
    void solve(std::vector<double>& b) const {
        const int n = static_cast<int>(first.size());
        for (int i = 0; i < n; ++i) { const double* r = v.data() + start[ix(i)]; const int f = first[ix(i)]; b[ix(i)] = (b[ix(i)] - sum(r, b.data() + f, i - f)) / r[i - f]; }
        for (int i = n - 1; i >= 0; --i) { const double* r = v.data() + start[ix(i)]; const int f = first[ix(i)]; b[ix(i)] /= r[i - f]; for (int j = f; j < i; ++j) b[ix(j)] -= r[j - f] * b[ix(i)]; }
    }
    // four sums side by side in a fixed order
    static double sum(const double* a, const double* b, int n) {
        double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        int k = 0;
        for (; k + 3 < n; k += 4) { s0 += a[k] * b[k]; s1 += a[k + 1] * b[k + 1]; s2 += a[k + 2] * b[k + 2]; s3 += a[k + 3] * b[k + 3]; }
        for (; k < n; ++k) s0 += a[k] * b[k];
        return (s0 + s1) + (s2 + s3);
    }
};

struct Frame { D3 t; D4 r; D3 s{1, 1, 1}; };

struct Solver {
    const Avatar& avatar;
    Body body;
    std::vector<Pose> base;          // local poses at the clip's frames
    int frames = 0, fine = 1, samples = 0;
    double step = 0;                 // seconds between two samples
    bool loop = false;
    std::vector<D3> way;             // per sample, from the first one on
    D3 lap_way, lap_hips;            // of a loop's lap; what hips that carry the way go in it, in their parent's frame
    D4 lap_turn;
    double share = 1;                // of the way
    bool share_free = false, pinned = false;
    bool starts = true, ends = true;         // it holds the clip's first sample, and its last
    bool tied_start = false, tied_end = false;  // the change is given there, with its rate
    int share_unknown = -1;
    std::vector<Joint> joints;
    std::vector<Goal> goals;
    std::vector<int> chain;          // the bones the solve places, parent first
    std::vector<std::vector<Frame>> model;  // per sample, per bone of the rig; or one sample at a time
    int posed_from = 0;              // the sample `model` begins at
    double contact = 1e-4;           // metres a contact's miss weighs one at
    int unknowns = 0, largest = 0;   // now, and at the level with the most

    Solver(const Avatar& a, Body b) : avatar(a), body(std::move(b)) {}

    [[nodiscard]] double seconds(int n) const { return step * static_cast<double>(n); }

    // the bone's local transform at a sample as the written curves play it
    [[nodiscard]] Frame local(int bone, int n) const {
        const int f = std::min(n / fine, frames - 1), g = std::min(f + 1, frames - 1);
        const double u = static_cast<double>(n - f * fine) / static_cast<double>(fine);
        const Bone &a = base[ix(f)][ix(bone)], &b = base[ix(g)][ix(bone)];
        Frame out{wide(a.t) * (1 - u) + wide(b.t) * u, {}, wide(a.s) * (1 - u) + wide(b.s) * u};
        const Joint* turned = nullptr;
        for (const Joint& j : joints) {
            if (j.bone != bone) continue;
            if (!j.travel) { turned = &j; continue; }
            out.t = out.t + j.change[ix(f)] * (1 - u) + j.change[ix(g)] * u;
        }
        if (turned == nullptr) out.r = mix(wide(a.r), wide(b.r), u);
        else if (turned->stride == 1) out.r = turned->base[ix(n)] * exp_of(turned->change[ix(n)]);
        else out.r = u > 0 ? mix(turned->base[ix(f)] * exp_of(turned->change[ix(f)]), turned->base[ix(g)] * exp_of(turned->change[ix(g)]), u) : turned->base[ix(f)] * exp_of(turned->change[ix(f)]);
        return out;
    }
    void pose(int n) {
        if (model.size() == 1) posed_from = n;
        std::vector<Frame>& m = model[ix(n - posed_from)];
        for (const int b : chain) {
            const int p = avatar.skeleton.parents[ix(b)];
            const Frame l = local(b, n);
            if (p < 0) { m[ix(b)] = l; continue; }
            const Frame& a = m[ix(p)];
            m[ix(b)] = {a.t + turn(a.r, D3{a.s.x * l.t.x, a.s.y * l.t.y, a.s.z * l.t.z}), unit(a.r * l.r), {a.s.x * l.s.x, a.s.y * l.s.y, a.s.z * l.s.z}};
        }
    }
    [[nodiscard]] const std::vector<Frame>& posed(int n) const { return model[ix(n - posed_from)]; }
    [[nodiscard]] D3 on_ground(D3 p, int n, int lap) const {
        const D3 at = p + way[ix(n)] * share;
        return lap == 0 ? at : turn(lap_turn, at) + lap_way * share;
    }
    [[nodiscard]] D3 point(const Goal& g, int n) const { const Frame& b = posed(n)[ix(g.limb->end)]; return b.t + turn(b.r, g.local); }
    [[nodiscard]] D3 miss(const Goal& g, int n) const {
        const D3 p = point(g, n);
        if (g.carrier >= 0) { const Frame& c = posed(n)[ix(g.carrier)]; return p - c.t - turn(c.r, g.offset[ix(n - g.from)]); }
        return on_ground(p, n, g.lap_at(n)) - g.place;
    }

    // from the place the contact was to have
    [[nodiscard]] D3 lacks(const Goal& g, int n) const { return miss(g, n) + (g.carrier >= 0 ? turn(posed(n)[ix(g.carrier)].r, g.shift) : g.shift); }

    // heel, ball and the toes' tip
    [[nodiscard]] D3 sole(const Limb& l, int k, int n) const {
        const Frame& b = posed(n)[ix(k == 2 && l.toes >= 0 ? l.toes : l.end)];
        return b.t + turn(b.r, wide(k == 0 ? l.heel : k == 1 ? l.ball : l.tip));
    }

    // --- the pass -----------------------------------------------------------------------------------------------------
    std::vector<std::vector<std::vector<Entry>>> in_force;  // per joint and sample
    Skyline normal;
    std::vector<double> slope;

    // splines of one spacing for the pass, where `wanted` says per joint and sample
    void keys(double spacing, const std::vector<std::vector<char>>& wanted) {
        const double length = static_cast<double>(samples - 1);
        const int spans = std::max(loop ? 4 : 1, static_cast<int>(length / spacing + 0.5));
        const double h = length / static_cast<double>(spans);
        struct Place { double centre; int joint, key; };
        std::vector<Place> order, seam;
        for (std::size_t q = 0; q < joints.size(); ++q) {
            Joint& j = joints[q];
            j.centre.clear();
            // a curve written at the clip's own frames cannot follow a finer spline
            const double own = std::max(h, static_cast<double>(j.stride));
            const int n = own > h ? std::max(loop ? 4 : 1, static_cast<int>(length / own + 0.5)) : spans;
            j.spacing = length / static_cast<double>(n);
            for (int k = loop ? 0 : -1; k < (loop ? n : n + 2); ++k) {
                if ((tied_start && k < 2) || (tied_end && k > n - 2)) continue;
                const double c = static_cast<double>(k) * j.spacing;
                bool used = false;
                const int reach = static_cast<int>(2 * j.spacing) + 1, middle = static_cast<int>(c);
                for (int s = middle - reach; s <= middle + reach && !used; ++s) {
                    if (std::fabs(static_cast<double>(s) - c) >= 1.5 * j.spacing) continue;
                    const int w = loop ? ((s % (samples - 1)) + samples - 1) % (samples - 1) : s;
                    used = w >= 0 && w < samples && wanted[q][ix(w)] != 0;
                }
                if (!used) continue;
                const bool wraps = loop && (c - 2 * j.spacing < 0 || c + 2 * j.spacing > length);
                (wraps ? seam : order).push_back(Place{c, static_cast<int>(q), static_cast<int>(j.centre.size())});
                j.centre.push_back(c);
            }
            j.index.assign(j.centre.size(), 0);
        }
        std::stable_sort(order.begin(), order.end(), [](const Place& a, const Place& b) { return a.centre < b.centre; });
        order.insert(order.end(), seam.begin(), seam.end());
        unknowns = 0;
        for (const Place& p : order) { Joint& j = joints[ix(p.joint)]; j.index[ix(p.key)] = unknowns; unknowns += j.parts(); }
        share_unknown = share_free ? unknowns++ : -1;
        for (Goal& g : goals) { g.unknown = g.carrier < 0 && g.loose > 0 ? unknowns : -1; if (g.unknown >= 0) unknowns += 2; }
        largest = std::max(largest, unknowns);
        in_force.assign(joints.size(), {});
        for (std::size_t q = 0; q < joints.size(); ++q) {
            Joint& j = joints[q];
            const int written = (samples - 1) / j.stride + 1;
            j.at.assign(ix(written), {});
            for (std::size_t k = 0; k < j.centre.size(); ++k) for (int s = 0; s < written; ++s) {
                const double x = static_cast<double>(s * j.stride) - j.centre[k];
                double w = spline(x / j.spacing);
                if (loop) w += spline((x - length) / j.spacing) + spline((x + length) / j.spacing);
                if (w > 0) j.at[ix(s)].push_back(Entry{static_cast<int>(k), w});
            }
            in_force[q].resize(ix(samples));
            for (int n = 0; n < samples; ++n) {
                const int a = n / j.stride, r = n % j.stride;
                const double u = static_cast<double>(r) / static_cast<double>(j.stride);
                std::vector<Entry>& e = in_force[q][ix(n)];
                e = j.at[ix(a)];
                if (r == 0) continue;
                for (Entry& x : e) x.w *= 1 - u;
                for (const Entry& y : j.at[ix(a + 1)]) {
                    const auto it = std::find_if(e.begin(), e.end(), [&](const Entry& x) { return x.key == y.key; });
                    if (it != e.end()) it->w += y.w * u; else e.push_back(Entry{y.key, y.w * u});
                }
            }
        }
        // a row reaches over two keys of the slowest curve; whatever is in force within that window may meet, round the seam too
        std::vector<int> low(ix(samples), unknowns), first(ix(unknowns));
        for (int n = 0; n < samples; ++n) for (std::size_t q = 0; q < joints.size(); ++q) for (const Entry& e : in_force[q][ix(n)]) low[ix(n)] = std::min(low[ix(n)], joints[q].index[ix(e.key)]);
        for (int i = 0; i < unknowns; ++i) first[ix(i)] = i;
        const int laps = samples - 1, look = std::min(2 * fine, laps);
        for (int n = 0; n < samples; ++n) {
            int l = unknowns;
            for (int k = n - look; k <= n + look; ++k) {
                if (!loop && (k < 0 || k >= samples)) continue;
                const int w = loop ? ((k % laps) + laps) % laps : k;
                l = std::min({l, low[ix(w)], loop && w == 0 ? low.back() : unknowns});
            }
            for (std::size_t q = 0; q < joints.size(); ++q) for (const Entry& e : in_force[q][ix(n)]) for (int p = 0; p < joints[q].parts(); ++p) {
                int& f = first[ix(joints[q].index[ix(e.key)] + p)];
                f = std::min(f, l);
            }
        }
        if (share_unknown >= 0) first[ix(share_unknown)] = 0;
        for (const Goal& g : goals) if (g.unknown >= 0) first[ix(g.unknown)] = first[ix(g.unknown + 1)] = 0;
        normal.shape(first);
        slope.assign(ix(unknowns), 0.0);
        gathered.assign(ix(unknowns), 0.0);
        met.assign(ix(unknowns), 0);
    }

    // --- a residual row, gathered over the unknowns -------------------------------------------------------------------
    std::vector<double> gathered, line;
    std::vector<std::size_t> runs;
    std::vector<char> met;
    std::vector<int> touched;
    void gather(int unknown, double d) {
        if (met[ix(unknown)] == 0) { met[ix(unknown)] = 1; touched.push_back(unknown); }
        gathered[ix(unknown)] += d;
    }
    void gather(std::size_t joint, int part, int n, double d) { for (const Entry& e : in_force[joint][ix(n)]) gather(joints[joint].index[ix(e.key)] + part, d * e.w); }
    void gather_key(std::size_t joint, int part, int key, double d) { for (const Entry& e : joints[joint].at[ix(key)]) gather(joints[joint].index[ix(e.key)] + part, d * e.w); }
    void close(double r, bool build) {
        cost += r * r;
        if (build) {
            std::ranges::sort(touched);
            line.clear();
            runs.clear();
            for (std::size_t a = 0; a < touched.size(); ++a) {
                if (a == 0 || touched[a] != touched[a - 1] + 1) runs.push_back(a);
                line.push_back(gathered[ix(touched[a])]);
            }
            for (std::size_t a = 0; a < touched.size(); ++a) {
                const int i = touched[a], from = normal.first[ix(i)];
                double* const row = normal.v.data() + normal.start[ix(i)];
                const double x = line[a];
                slope[ix(i)] += x * r;
                for (std::size_t k = 0; k < runs.size() && runs[k] <= a; ++k) {
                    const std::size_t begin = runs[k], count = std::min(k + 1 < runs.size() ? runs[k + 1] : touched.size(), a + 1) - begin;
                    double* const to = row + (touched[begin] - from);
                    const double* const of = line.data() + begin;
                    for (std::size_t b = 0; b < count; ++b) to[b] += x * of[b];
                }
            }
        }
        for (const int t : touched) { gathered[ix(t)] = 0; met[ix(t)] = 0; }
        touched.clear();
    }

    [[nodiscard]] D3 change_at(const Joint& j, int n) const {
        const int a = n / j.stride, r = n % j.stride;
        if (r == 0) return j.change[ix(a)];
        const double u = static_cast<double>(r) / static_cast<double>(j.stride);
        return j.change[ix(a)] * (1 - u) + j.change[ix(a + 1)] * u;
    }
    // per joint and part the model-space axis at a sample
    void axes(int n, std::vector<std::array<D3, 3>>& out) const {
        out.resize(joints.size());
        for (std::size_t q = 0; q < joints.size(); ++q) {
            const Joint& j = joints[q];
            const int up = avatar.skeleton.parents[ix(j.bone)];
            const D3 d = change_at(j, n);
            for (int p = 0; p < j.parts(); ++p) {
                const D3 e = j.direction(p);
                if (!j.travel) { out[q][ix(p)] = turn(posed(n)[ix(j.bone)].r, right_jacobian(d, e)); continue; }
                const Frame a = up >= 0 ? posed(n)[ix(up)] : Frame{};
                out[q][ix(p)] = turn(a.r, D3{a.s.x * e.x, a.s.y * e.y, a.s.z * e.z});
            }
        }
    }
    [[nodiscard]] D3 moved(std::size_t q, int part, const std::vector<std::array<D3, 3>>& axis, int n, D3 p) const {
        return joints[q].travel ? axis[q][ix(part)] : cross(axis[q][ix(part)], p - posed(n)[ix(joints[q].bone)].t);
    }
    static double part_of(D3 v, int c) { return c == 0 ? v.x : c == 1 ? v.y : v.z; }

    double assemble(bool build) {
        cost = 0;
        for (int n = 0; n < samples; ++n) pose(n);
        if (build) { std::fill(normal.v.begin(), normal.v.end(), 0.0); std::fill(slope.begin(), slope.end(), 0.0); }
        const double floor = static_cast<double>(body.floor), density = std::sqrt(step * 30);
        std::vector<std::array<D3, 3>> axis;
        for (int n = 0; n < samples; ++n) {
            if (build) axes(n, axis);
            for (const Goal& g : goals) {
                const int lap = g.lap_at(n);
                if (lap < 0) continue;
                const bool next = lap != 0;
                const double w = g.ease / contact;
                const D3 m = miss(g, n), p = point(g, n);
                const D3 load = g.carrier >= 0 ? posed(n)[ix(g.carrier)].t + turn(posed(n)[ix(g.carrier)].r, g.offset[ix(n - g.from)]) : D3{};
                for (int c = 0; c < 3; ++c) {
                    if (build) {
                        for (std::size_t q = 0; q < joints.size(); ++q) {
                            const bool own = joints[q].below[ix(g.limb->end)] != 0, load_moves = g.carrier >= 0 && joints[q].below[ix(g.carrier)] != 0;
                            if (!own && !load_moves) continue;
                            for (int k = 0; k < joints[q].parts(); ++k) {
                                D3 d = own ? moved(q, k, axis, n, p) : D3{};
                                if (load_moves) d = d - moved(q, k, axis, n, load);
                                if (next) d = turn(lap_turn, d);
                                gather(q, k, n, w * part_of(d, c));
                            }
                        }
                        if (g.carrier < 0 && share_unknown >= 0) gather(share_unknown, w * part_of(next ? turn(lap_turn, way[ix(n)]) + lap_way : way[ix(n)], c));
                        if (g.unknown >= 0 && c != 1) gather(g.unknown + (c == 0 ? 0 : 1), -w);
                    }
                    close(w * part_of(m, c), build);
                }
                if (g.carrier < 0 && !g.level.empty()) {
                    // a standing foot does not tip over its own length
                    const D3 side = turn(posed(n)[ix(g.limb->end)].r, g.across);
                    const double v = std::min(g.ease, 1.0) / 0.005;
                    if (build) for (std::size_t q = 0; q < joints.size(); ++q) if (!joints[q].travel && joints[q].below[ix(g.limb->end)] != 0)
                        for (int k = 0; k < joints[q].parts(); ++k) gather(q, k, n, v * cross(axis[q][ix(k)], side).y);
                    close(v * (side.y - g.level[ix(n - g.from)]), build);
                }
                if (g.carrier < 0) continue;
                const D4 hand = posed(n)[ix(g.limb->end)].r;
                const D3 off = log_of(conj(posed(n)[ix(g.carrier)].r * g.hold[ix(n - g.from)]) * hand);
                const double v = std::min(g.ease, 1.0) / 0.01;
                for (int c = 0; c < 3; ++c) {
                    if (build) for (std::size_t q = 0; q < joints.size(); ++q) {
                        const bool own = joints[q].below[ix(g.limb->end)] != 0, load_moves = joints[q].below[ix(g.carrier)] != 0;
                        if (joints[q].travel || own == load_moves) continue;
                        for (int k = 0; k < joints[q].parts(); ++k) gather(q, k, n, (own ? v : -v) * part_of(turn(conj(hand), axis[q][ix(k)]), c));
                    }
                    close(v * part_of(off, c), build);
                }
            }
            for (const Limb& l : body.limbs) {
                if (l.hand) continue;
                for (int k = 0; k < 3; ++k) {
                    const int bone = k == 2 && l.toes >= 0 ? l.toes : l.end;
                    const D3 p = sole(l, k, n);
                    if (p.y >= floor) continue;
                    constexpr double w = 1 / 0.0005;
                    if (build) for (std::size_t q = 0; q < joints.size(); ++q) if (joints[q].below[ix(bone)] != 0)
                        for (int c = 0; c < joints[q].parts(); ++c) gather(q, c, n, w * moved(q, c, axis, n, p).y);
                    close(w * (p.y - floor), build);
                }
            }
        }
        for (std::size_t q = 0; q < joints.size(); ++q) {
            const Joint& j = joints[q];
            const int last = static_cast<int>(j.change.size()) - 1;
            const double dt = step * static_cast<double>(j.stride), dense = density * std::sqrt(static_cast<double>(j.stride));
            for (int s = 0; s <= last; ++s) {
                const D3 d = j.change[ix(s)];
                const bool inside = s > 0 && s < last;
                const D3 before = s > 0 ? j.change[ix(s - 1)] : loop ? j.change[ix(last - 1)] : d, after = s < last ? j.change[ix(s + 1)] : loop ? j.change[1] : d;
                for (int k = 0; k < j.parts(); ++k) {
                    const D3 e = j.direction(k);
                    const double a = dense / j.value, b = dense / (j.rate * dt), c = dense / (j.bend * dt * dt);
                    if (build) gather_key(q, k, s, a);
                    close(a * dot(d, e), build);
                    if (s < last) {
                        if (build) { gather_key(q, k, s + 1, b); gather_key(q, k, s, -b); }
                        close(b * dot(after - d, e), build);
                    }
                    if (inside || (loop && s == 0)) {
                        if (build) { gather_key(q, k, s + 1, c); gather_key(q, k, s, -2 * c); gather_key(q, k, s > 0 ? s - 1 : last - 1, c); }
                        close(c * dot(after + before - d * 2, e), build);
                    }
                }
                if (j.travel) continue;
                constexpr double w = 1 / 0.01;
                if (j.hinge) {
                    const double f = j.flex[ix(s)] + dot(d, j.axis), over = f > j.flex_high ? f - j.flex_high : f < j.flex_low ? f - j.flex_low : 0;
                    if (over != 0) { if (build) gather_key(q, 0, s, w); close(w * over, build); }
                } else if (j.limit > 0) {
                    const D3 r = log_of(conj(wide(avatar.skeleton.rest[ix(j.bone)].r)) * j.base[ix(s)] * exp_of(d));
                    const double a = size(r);
                    if (a > j.limit) { if (build) for (int k = 0; k < 3; ++k) gather_key(q, k, s, w * dot(r * (1 / a), right_jacobian(d, j.direction(k)))); close(w * (a - j.limit), build); }
                }
                if (j.turn > 0 && s < last) {
                    const D4 one = j.base[ix(s)] * exp_of(d), two = j.base[ix(s + 1)] * exp_of(after), way_of = conj(one) * two;
                    const D3 r = log_of(way_of);
                    const double a = size(r), over = a / dt - j.turn;
                    if (over > 0) {
                        const double v = density / (0.02 * j.turn);
                        const D3 to = r * (1 / a);
                        if (build) for (int k = 0; k < j.parts(); ++k) {
                            gather_key(q, k, s + 1, v / dt * dot(to, right_jacobian(after, j.direction(k))));
                            gather_key(q, k, s, -v / dt * dot(to, turn(conj(way_of), right_jacobian(d, j.direction(k)))));
                        }
                        close(v * over, build);
                    }
                }
            }
        }
        // where the end point was set, the hips end on it
        if (pinned) for (std::size_t q = 0; q < joints.size(); ++q) if (joints[q].kind == "hips") for (const int s : {0, static_cast<int>(joints[q].change.size()) - 1}) for (int k = 0; k < joints[q].parts() && (s == 0 ? starts : ends); ++k) {
            const double w = 1 / (joints[q].travel ? 0.0005 : 0.002);
            if (build) gather_key(q, k, s, w);
            close(w * dot(joints[q].change[ix(s)], joints[q].direction(k)), build);
        }
        if (share_free) { if (build && share_unknown >= 0) gather(share_unknown, 1 / 0.05); close((share - 1) / 0.05, build); }
        for (const Goal& g : goals) if (g.carrier < 0 && g.loose > 0) for (int c = 0; c < 2; ++c) {
            const double w = 1 / g.loose;
            if (build && g.unknown >= 0) gather(g.unknown + c, w);
            close(w * (c == 0 ? g.place.x - g.want.x : g.place.z - g.want.z), build);
        }
        return cost;
    }

    struct Held { std::vector<std::vector<D3>> change; std::vector<D3> place; double share = 1; };
    [[nodiscard]] Held hold() const { Held h; for (const Joint& j : joints) h.change.push_back(j.change); for (const Goal& g : goals) h.place.push_back(g.place); h.share = share; return h; }
    void restore(const Held& h) { for (std::size_t q = 0; q < joints.size(); ++q) joints[q].change = h.change[q]; for (std::size_t g = 0; g < goals.size(); ++g) goals[g].place = h.place[g]; share = h.share; }
    void move(const std::vector<double>& x, double by) {
        for (Joint& j : joints) for (std::size_t s = 0; s < j.change.size(); ++s) for (const Entry& e : j.at[s]) for (int k = 0; k < j.parts(); ++k)
            j.change[s] = j.change[s] + j.direction(k) * (by * e.w * x[ix(j.index[ix(e.key)] + k)]);
        if (share_unknown >= 0) share += by * x[ix(share_unknown)];
        for (Goal& g : goals) if (g.unknown >= 0) { g.place.x += by * x[ix(g.unknown)]; g.place.z += by * x[ix(g.unknown + 1)]; }
    }

    int steps = 0;
    // damped least squares with a step limit: no joint turns by more than a third of a radian at once
    void improve(int most) {
        double now = assemble(true), damp = 1e-6;
        for (int it = 0; it < most; ++it) {
            const Skyline kept = normal;
            const std::vector<double> down = slope;
            const Held held = hold();
            bool better = false;
            double next = now;
            for (int retry = 0; retry < 8 && !better; ++retry) {
                normal = kept;
                for (int i = 0; i < unknowns; ++i) normal.at(i, i) += damp * kept.v[kept.start[ix(i) + 1] - 1] + 1e-9;
                std::vector<double> x = down;
                if (!normal.factor()) { damp = damp * 100 + 1e-6; continue; }
                normal.solve(x);
                double farthest = 0;
                for (const Joint& j : joints) for (const auto& key : j.at) for (int k = 0; k < j.parts(); ++k) {
                    double d = 0;
                    for (const Entry& e : key) d += e.w * x[ix(j.index[ix(e.key)] + k)];
                    farthest = std::max(farthest, std::fabs(d) / (j.travel ? 0.35 * static_cast<double>(body.size) : 0.35));
                }
                move(x, farthest > 1 ? -1 / farthest : -1);
                next = assemble(false);
                better = next < now;
                if (!better) { restore(held); damp = damp * 10 + 1e-6; }
            }
            ++steps;
            if (!better) { normal = kept; slope = down; break; }
            damp *= 0.1;
            const bool done = now - next < 1e-5 * now;
            now = next;
            if (done || it + 1 == most) break;
            (void)assemble(true);
        }
    }

    // where a cubic through every `spacing`-th sample of the joint's own curve leaves it by more than a tenth of its range
    [[nodiscard]] std::vector<char> own_content(const Joint& j, double spacing) const {
        std::vector<char> out(ix(samples), 0);
        const int h = static_cast<int>(spacing + 0.5), last = static_cast<int>(j.change.size()) - 1;
        if (j.travel || h <= j.stride) return out;
        const auto key = [&](int n) { const int s = n / j.stride; return j.base[ix(loop ? ((s % last) + last) % last : std::clamp(s, 0, last))]; };
        double range = 0;
        for (int s = 0; s <= last; ++s) range = std::max(range, size(log_of(conj(j.base.front()) * j.base[ix(s)])));
        const double allowed = std::max(0.0175, 0.1 * range);
        for (int n = 0; n < samples; n += j.stride) {
            const int k = n / h * h;
            const double u = static_cast<double>(n - k) / static_cast<double>(h), u2 = u * u, u3 = u2 * u;
            const std::array<double, 4> w{(-u3 + 2 * u2 - u) / 2, (3 * u3 - 5 * u2 + 2) / 2, (-3 * u3 + 4 * u2 + u) / 2, (u3 - u2) / 2};
            const D4 about = key(k);
            D4 sum{0, 0, 0, 0};
            for (int c = 0; c < 4; ++c) {
                D4 q = key(k + (c - 1) * h);
                if (q.x * about.x + q.y * about.y + q.z * about.z + q.w * about.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
                sum = {sum.x + q.x * w[ix(c)], sum.y + q.y * w[ix(c)], sum.z + q.z * w[ix(c)], sum.w + q.w * w[ix(c)]};
            }
            if (size(log_of(conj(unit(sum)) * key(n))) > allowed) for (int s = n; s < std::min(samples, n + j.stride); ++s) out[ix(s)] = 1;
        }
        return out;
    }

    void run() {
        double spacing = std::max(1.0, 0.25 / step), before = 0;
        contact = 0.003;
        for (int pass = 0; pass < 12; ++pass) {
            std::vector<std::vector<char>> wanted(joints.size(), std::vector<char>(ix(samples), pass == 0 ? 1 : 0));
            bool any = pass == 0;
            if (pass > 0) {
                for (std::size_t q = 0; q < joints.size(); ++q) if (spacing >= 0.75 * static_cast<double>(joints[q].stride)) wanted[q] = own_content(joints[q], before);
                const int reach = static_cast<int>(spacing + 0.5);
                for (const Goal& g : goals) for (int n = g.from; n < g.end(); ++n) {
                    if (g.lap_at(n) < 0 || g.ease < 1 || size(miss(g, n)) < 0.00005) continue;
                    for (std::size_t q = 0; q < joints.size(); ++q) {
                        if (joints[q].below[ix(g.limb->end)] == 0 && (g.carrier < 0 || joints[q].below[ix(g.carrier)] == 0)) continue;
                        if (spacing < 0.75 * static_cast<double>(joints[q].stride)) continue;
                        for (int k = std::max(0, n - reach); k <= std::min(samples - 1, n + reach); ++k) wanted[q][ix(k)] = 1;
                    }
                }
                for (const Limb& l : body.limbs) for (int n = 0; n < samples && !l.hand; ++n) {
                    const int bone = l.toes >= 0 ? l.toes : l.end;
                    if (std::min({sole(l, 0, n).y, sole(l, 1, n).y, sole(l, 2, n).y}) > static_cast<double>(body.floor) - 0.0003) continue;
                    for (std::size_t q = 0; q < joints.size(); ++q) if (joints[q].below[ix(bone)] != 0 && spacing >= 0.75 * static_cast<double>(joints[q].stride))
                        for (int k = std::max(0, n - reach); k <= std::min(samples - 1, n + reach); ++k) wanted[q][ix(k)] = 1;
                }
                for (const auto& w : wanted) any = any || std::find(w.begin(), w.end(), 1) != w.end();
            }
            if (any) { keys(spacing, wanted); improve(pass == 0 ? 14 : 6); }
            if (spacing <= 1) break;
            before = spacing;
            spacing = std::max(1.0, spacing * 0.5);
            contact = std::max(0.0001, contact * 0.4);
        }
    }

    double cost = 0;

    // the frames from one to another as a solve of their own, the change so far with them; before frame 0 a loop's end stands
    [[nodiscard]] Solver piece(int first, int end) const {
        Solver w(avatar, body);
        const int a = first * fine, laps = samples - 1;
        w.frames = end - first + 1;
        w.fine = fine;
        w.samples = (end - first) * fine + 1;
        w.step = step;
        w.starts = first <= 0;
        w.ends = end == frames - 1;
        w.tied_start = first > 0;
        w.tied_end = w.ends && loop;
        const auto in_clip = [&](int i) { return a + i < 0 ? a + i + laps : a + i; };
        for (int f = first; f <= end; ++f) {
            w.base.push_back(base[ix(f < 0 ? f + frames - 1 : f)]);
            if (f < 0) w.base.back()[ix(body.hips)].t = sub(w.base.back()[ix(body.hips)].t, narrow(lap_hips));
        }
        for (int i = 0; i < w.samples; ++i) w.way.push_back(way[ix(in_clip(i))]);
        w.lap_way = lap_way;
        w.lap_turn = lap_turn;
        w.share = share;
        w.share_free = share_free;
        w.pinned = pinned;
        w.chain = chain;
        for (const Joint& j : joints) {
            Joint p;
            static_cast<JointRule&>(p) = j;
            for (int i = 0; i < w.samples; i += j.stride) {
                const std::size_t k = ix(in_clip(i) / j.stride);
                p.change.push_back(j.change[k]);
                p.base.push_back(j.base[k]);
                if (!j.flex.empty()) p.flex.push_back(j.flex[k]);
            }
            w.joints.push_back(std::move(p));
        }
        // hips that carry the way stand a lap back before the seam
        const bool back = size(lap_hips) > 0;
        for (const Goal& g : goals) {
            if (a >= 0 && (g.end() <= a || g.from >= a + w.samples)) continue;
            int from = w.samples, to = -1;
            for (int i = 0; i < w.samples; ++i) if (g.lap_at(in_clip(i)) >= 0) { from = std::min(from, i); to = i; }
            if (to < 0) continue;
            Goal p;
            static_cast<Aim&>(p) = g;
            p.from = from;
            for (int i = from; i <= to; ++i) {
                const int n = in_clip(i), lap = g.lap_at(n);
                const std::size_t k = lap < 0 ? 0 : ix(n - g.from);
                p.lap.push_back(static_cast<signed char>(lap == 0 && back && a + i < 0 ? 1 : lap));
                p.stood.push_back(g.stood[k]);
                if (!g.offset.empty()) { p.offset.push_back(g.offset[k]); p.hold.push_back(g.hold[k]); }
                if (!g.level.empty()) p.level.push_back(g.level[k]);
            }
            w.goals.push_back(std::move(p));
        }
        w.model.assign(ix(w.samples), std::vector<Frame>(avatar.skeleton.size()));
        return w;
    }
    // what a piece found: all of it up to its sample `cut`, fading out behind it, and before the seam fading in
    void take(const Solver& w, int first, int cut) {
        const int a = first * fine;
        for (std::size_t q = 0; q < joints.size(); ++q) {
            std::vector<D3>& to = joints[q].change;
            const int stride = joints[q].stride;
            for (int i = 0; i < w.samples; i += stride) {
                const D3 d = w.joints[q].change[ix(i / stride)];
                if (a + i < 0) { to[ix((a + i + samples - 1) / stride)] = d * (1 - fall(static_cast<double>(i) / static_cast<double>(-a))); continue; }
                to[ix((a + i) / stride)] = i <= cut ? d : d * fall(static_cast<double>(i - cut) / static_cast<double>(w.samples - 1 - cut));
                if (a < 0 && a + i == 0) to.back() = d;
            }
        }
        for (const Goal& found : w.goals) {
            bool placed = false;
            for (int i = std::max(found.from, -a); i < found.end() && i <= cut && !placed; ++i) placed = found.lap_at(i) >= 0;
            if (!placed) continue;
            const auto g = std::find_if(goals.begin(), goals.end(), [&](const Goal& x) { return x.contact == found.contact; });
            if (found.given && !g->given) for (D3& o : g->offset) o = o + found.shift;
            static_cast<Aim&>(*g) = found;
            g->loose = 0;
            g->given = true;
        }
    }
};
constexpr int kMostSamples = 60000;            // a clip's keys count to 65535
constexpr double kOnce = 8, kPiece = 6, kOver = 1.5;  // seconds: a clip solved as one, else its pieces and what two of them share

struct Kind { const char* kind; double value, rate, bend, limit; };
// what a change of a joint weighs one at: radians (the hips' place: shares of the body's size), a second, a second squared; and its limit in degrees from rest
constexpr Kind kKinds[] = {
    {"hips", 0.06, 0.35, 5, 0}, {"spine", 0.08, 0.5, 7, 60}, {"chest", 0.08, 0.5, 7, 60}, {"upper_chest", 0.08, 0.5, 7, 60}, {"shoulder", 0.12, 0.7, 10, 45},
    {"upper_arm", 0.3, 1.5, 20, 175}, {"lower_arm", 0.4, 2, 25, 0}, {"hand", 0.25, 1.5, 20, 95}, {"upper_leg", 0.25, 1.2, 16, 140}, {"lower_leg", 0.35, 1.6, 20, 0},
    {"foot", 0.25, 1.5, 20, 75}, {"toes", 0.3, 2, 25, 80}};

int first_child(const Skeleton& rig, const Body& body, int bone, std::string_view kind) {
    for (std::size_t j = 0; j < body.joints.size(); ++j) if (body.kinds[j] == kind) for (int b = rig.parents[ix(body.joints[j].second)]; b >= 0; b = rig.parents[ix(b)]) if (b == bone) return body.joints[j].second;
    return -1;
}

// the rig's frames in model space at the clip's own frames
std::vector<Pose> models(const Skeleton& rig, const std::vector<Pose>& local) {
    std::vector<Pose> out(local.size());
    for (std::size_t f = 0; f < local.size(); ++f) rig.to_model(local[f], out[f]);
    return out;
}

struct Task {
    ClipSource out;                    // what the solve starts from: its bones are the ones written
    std::vector<Pose> base;
    std::vector<Contact> contacts;     // in the target's names
    const Clip* source = nullptr;
    const Avatar* source_avatar = nullptr;
    Retarget map;
    bool own = false;
    Vec3 ground;                       // the source's speed over the ground, in the target's size and facing
    int mover = -1;                    // the bone that carries the way
};

std::string fixed(double v, int digits) {
    char text[40];
    std::snprintf(text, sizeof text, "%.*f", digits, v);
    return text;
}

// the bone above the hips that carries the way, in model space: what stands over it does not move
struct Stem {
    bool there = false;
    D4 turned;
    double scale = 1;
    [[nodiscard]] D3 out(D3 v) const { return turn(turned, v * scale); }
    [[nodiscard]] D3 in(D3 v) const { return turn(conj(turned), v) * (1 / scale); }
};
Stem stem_of(const Skeleton& rig, const Pose& first, const std::vector<BoneCurves>& curves, int mover, int hips) {
    Stem s;
    if (mover < 0 || mover == hips) return s;
    for (int b = hips; b >= 0; b = rig.parents[ix(b)]) s.there = s.there || b == mover;
    for (int b = rig.parents[ix(mover)]; b >= 0; b = rig.parents[ix(b)])
        for (const BoneCurves& c : curves) if ((c.has_t || c.has_r || c.has_s) && c.bone == rig.names[ix(b)]) s.there = false;
    if (const int over = rig.parents[ix(mover)]; over >= 0 && s.there) {
        Pose model;
        rig.to_model(first, model);
        s.turned = wide(model[ix(over)].r);
        s.scale = std::max(1e-6, static_cast<double>(model[ix(over)].s.x));
    }
    return s;
}

ClipSource solve(Task& task, const Avatar& avatar, const SolveSettings& settings, SolveReport& report) {
    JAGE_PROFILE_ZONE("clip-solve", "animation");
    const Clip& clip = *task.source;
    const Skeleton& rig = avatar.skeleton;
    ClipSource& out = task.out;
    Solver s(avatar, detail::make_body(avatar));
    s.frames = static_cast<int>(task.base.size());
    s.loop = clip.settings.loop;
    const auto remark = [&](SolveRemark::Kind kind, const std::string& name, std::string text, double at, double amount) { report.remarks.push_back(SolveRemark{kind, name, std::move(text), static_cast<float>(at), static_cast<float>(amount)}); };
    const std::string unfit = s.body.hips < 0 ? "the body has no hips" : !(clip.duration > 0) ? "it has no duration" : s.frames < 3 ? "it has " + std::to_string(s.frames) + " frames, a solve takes three" : !(clip.duration <= settings.longest) ? "it is " + fixed(static_cast<double>(clip.duration), 1) + " s long, a solve takes " + fixed(static_cast<double>(settings.longest), 1) + " s" : s.frames > kMostSamples ? "it has " + std::to_string(s.frames) + " frames, a solve takes " + std::to_string(kMostSamples) : "";
    if (!unfit.empty()) { remark(SolveRemark::Kind::Clip, "clip", "not solved: " + unfit, 0, 0); return out; }
    const double frame = static_cast<double>(clip.duration) / static_cast<double>(s.frames - 1);

    // the way of the bone that carries it, taken off the poses
    std::vector<D3> gone(task.base.size());
    const Stem stem = stem_of(rig, task.base.front(), out.bones, task.mover, s.body.hips);
    const bool carries = stem.there;
    const auto moved_by = [&](std::size_t f) { return stem.out(wide(sub(task.base[f][ix(task.mover)].t, task.base.front()[ix(task.mover)].t))); };
    const D3 went = carries ? moved_by(task.base.size() - 1) : D3{};
    const bool travels = carries && size(went) > 0.02 * static_cast<double>(s.body.size);
    // hips that carry the way themselves keep it in their poses; a loop's lap is what they have gone
    const std::vector<Pose> stood = carries ? std::vector<Pose>{} : models(rig, task.base);
    const auto hips_way = [&](std::size_t f) { D3 v = wide(sub(stood[f][ix(s.body.hips)].t, stood[0][ix(s.body.hips)].t)); v.y = 0; return v; };
    const bool walks = !carries && size(hips_way(stood.size() - 1)) > 0.02 * static_cast<double>(s.body.size);
    for (std::size_t f = 0; f < gone.size(); ++f) {
        if (walks) { gone[f] = hips_way(f); continue; }
        if (travels) { gone[f] = moved_by(f); gone[f].y = 0; }
        else gone[f] = wide(task.ground) * (frame * static_cast<double>(f));
    }
    // the end point moved and turned: the way bends with the share of it already gone
    const D3 end = wide(settings.end);
    const double end_turn = static_cast<double>(settings.end_turn) / kRad;
    const bool bends = size(end) > 0 || end_turn != 0;
    const std::vector<D3> old_way = gone;
    std::vector<double> done(gone.size(), 0.0);
    if (bends) {
        for (std::size_t f = 1; f < gone.size(); ++f) done[f] = done[f - 1] + size(gone[f] - gone[f - 1]);
        const double all = done.back();
        for (std::size_t f = 0; f < gone.size(); ++f) { const double u = static_cast<double>(f) / static_cast<double>(gone.size() - 1); done[f] = all > 1e-3 ? done[f] / all : u * u * (3 - 2 * u); }
        for (std::size_t f = 1; f < gone.size(); ++f) gone[f] = gone[f - 1] + turn(exp_of(D3{0, end_turn * 0.5 * (done[f] + done[f - 1]), 0}), old_way[f] - old_way[f - 1]);
        const D3 short_of = old_way.back() + end - gone.back();
        for (std::size_t f = 0; f < gone.size(); ++f) gone[f] = gone[f] + short_of * done[f];
        if (s.loop && !travels && !walks) { remark(SolveRemark::Kind::Unknown, "end", "the end of an in-place loop is its start: the end point stays", static_cast<double>(clip.duration), 0); gone = old_way; std::fill(done.begin(), done.end(), 0.0); }
        else if (!carries) for (std::size_t f = 0; f < task.base.size(); ++f) {
            const int up = rig.parents[ix(s.body.hips)];
            const Bone above = up >= 0 ? stood[f][ix(up)] : Bone{}, &h = stood[f][ix(s.body.hips)];
            const D4 round = exp_of(D3{0, end_turn * done[f], 0});
            const D3 at = wide(h.t) + gone[f] - old_way[f];
            Bone& b = task.base[f][ix(s.body.hips)];
            b.t = narrow(turn(conj(wide(above.r)), at - wide(above.t)));
            b.r = narrow(unit(conj(wide(above.r)) * (round * wide(h.r))));
        }
        else if (end_turn != 0) for (std::size_t f = 0; f < task.base.size(); ++f) { Bone& b = task.base[f][ix(task.mover)]; b.r = narrow(unit(conj(stem.turned) * exp_of(D3{0, end_turn * done[f], 0}) * stem.turned * wide(b.r))); }
    }
    if (travels) for (std::size_t f = 0; f < gone.size(); ++f) { const D3 up{0, moved_by(f).y, 0}; task.base[f][ix(task.mover)].t = add(task.base.front()[ix(task.mover)].t, narrow(stem.in(up))); }

    // the joints of the contacts' chains
    std::vector<char> chained(rig.size(), 0), limbs(rig.size(), 0);
    std::vector<int> carriers(task.contacts.size(), -1);
    const auto chain_up = [&](int bone) { for (int b = bone; b >= 0; b = rig.parents[ix(b)]) chained[ix(b)] = 1; };
    for (std::size_t c = 0; c < task.contacts.size(); ++c) {
        const Contact& at = task.contacts[c];
        const Limb* l = s.body.limb(at.limb, at.part == ContactPart::Palm);
        if (l == nullptr) { remark(SolveRemark::Kind::Unknown, contact_name(at), contact_name(at) + ": the body has no such limb", static_cast<double>(at.from), 0); continue; }
        chain_up(l->toes >= 0 && at.part != ContactPart::Palm ? l->toes : l->end);
        if (at.on.empty()) continue;
        int on = avatar.bone_of(at.on);
        if (on < 0) on = rig.find(at.on);
        for (; on >= 0 && carriers[c] < 0; on = rig.parents[ix(on)]) for (const auto& pair : task.map.pairs) if (pair.second == on) carriers[c] = on;
        if (carriers[c] < 0) remark(SolveRemark::Kind::Unknown, contact_name(at), contact_name(at) + ": no slot, bone or socket of this body has that name", static_cast<double>(at.from), 0);
        else chain_up(carriers[c]);
    }
    // the feet stay off the floor also where no contact asks for them
    for (const Limb& l : s.body.limbs) if (!l.hand) chain_up(l.toes >= 0 ? l.toes : l.end);

    // samples: as dense as a planted limb needs so that its turn between two of them stays on its arc
    const std::vector<Pose> plain = models(rig, task.base);
    double arc = 0;
    for (const Contact& at : task.contacts) {
        const Limb* l = s.body.limb(at.limb, at.part == ContactPart::Palm);
        if (l == nullptr) continue;
        for (std::size_t f = 0; f + 1 < plain.size(); ++f) {
            if (!contact_at(at, static_cast<float>(frame * static_cast<double>(f)))) continue;
            double way_of = 0;
            for (int b = l->end, k = 0; b >= 0 && k < 3; b = rig.parents[ix(b)], ++k) way_of = std::max(way_of, size(log_of(conj(wide(plain[f][ix(b)].r)) * wide(plain[f + 1][ix(b)].r))));
            arc = std::max(arc, static_cast<double>(s.body.size) * way_of * way_of / 8);
        }
    }
    s.fine = 1;
    while (arc / static_cast<double>(s.fine * s.fine) > 0.6 * static_cast<double>(settings.chord) && s.fine < 8 && static_cast<double>(2 * s.fine) / frame <= 240 && (s.frames - 1) * 2 * s.fine < kMostSamples) s.fine *= 2;
    s.samples = (s.frames - 1) * s.fine + 1;
    s.step = frame / static_cast<double>(s.fine);
    s.base = task.base;
    s.way.resize(ix(s.samples));
    for (int n = 0; n < s.samples; ++n) {
        const int f = std::min(n / s.fine, s.frames - 1), g = std::min(f + 1, s.frames - 1);
        const double u = static_cast<double>(n - f * s.fine) / static_cast<double>(s.fine);
        s.way[ix(n)] = gone[ix(f)] * (1 - u) + gone[ix(g)] * u;
    }
    s.lap_way = gone.back();
    if (walks) std::fill(s.way.begin(), s.way.end(), D3{});
    if (walks && s.loop) {
        const int up = rig.parents[ix(s.body.hips)];
        const Bone above = up >= 0 ? stood.front()[ix(up)] : Bone{};
        s.lap_hips = turn(conj(wide(above.r)), s.lap_way) * (1 / std::max(1e-6, static_cast<double>(above.s.x)));
    }
    if (carries && s.loop) {
        const D4 a = wide(task.base.front()[ix(task.mover)].r), b = wide(task.base.back()[ix(task.mover)].r);
        s.lap_turn = exp_of(D3{0, log_of(stem.turned * b * conj(stem.turned * a)).y, 0});
    }
    s.pinned = bends;
    s.share_free = !task.own && !walks && settings.places == Places::Moved && size(s.lap_way) > 0.02 * static_cast<double>(s.body.size);

    const ClipCheck from = check_clip({task.source, task.source_avatar}, {});
    const auto source_turn = [&](int bone) {
        for (const auto& [a, b] : task.map.pairs) if (b == bone) for (const auto& [slot, own] : detail::make_body(*task.source_avatar).joints) if (own == a) for (const JointCheck& j : from.joints) if (j.slot == slot) return static_cast<double>(j.turn);
        return 0.0;
    };
    const auto add_joint = [&](int bone, const std::string& slot, const std::string& kind, bool travel) {
        const auto k = std::find_if(std::begin(kKinds), std::end(kKinds), [&](const Kind& x) { return kind == x.kind; });
        Joint j;
        j.slot = slot;
        j.kind = kind;
        j.bone = bone;
        j.travel = travel;
        const bool limb = kind == "upper_leg" || kind == "lower_leg" || kind == "foot" || kind == "toes" || kind == "upper_arm" || kind == "lower_arm" || kind == "hand";
        j.stride = limb ? 1 : s.fine;
        const double scale = travel ? static_cast<double>(s.body.size) : 1.0;
        j.value = travel ? 0.05 * scale : k->value;
        j.rate = travel ? 0.15 * scale : k->rate;
        j.bend = travel ? 2.0 * scale : k->bend;
        j.below.assign(rig.size(), 0);
        for (std::size_t b = 0; b < rig.size(); ++b) for (int p = static_cast<int>(b); p >= 0; p = rig.parents[ix(p)]) if (p == bone) j.below[b] = 1;
        const int written = (s.samples - 1) / j.stride + 1;
        j.change.assign(ix(written), D3{});
        for (int w = 0; w < written; ++w) {
            const int n = w * j.stride, f = std::min(n / s.fine, s.frames - 1), g = std::min(f + 1, s.frames - 1);
            j.base.push_back(mix(wide(task.base[ix(f)][ix(bone)].r), wide(task.base[ix(g)][ix(bone)].r), static_cast<double>(n - f * s.fine) / static_cast<double>(s.fine)));
        }
        const double turned = travel ? 0 : source_turn(bone);
        j.turn = travel ? 0 : std::max(turned, 30.0) / kRad * static_cast<double>(settings.turn_limit) * 0.97;
        const int child = kind == "lower_leg" ? first_child(rig, s.body, bone, "foot") : kind == "lower_arm" ? first_child(rig, s.body, bone, "hand") : -1;
        const int parent = rig.parents[ix(bone)];
        if (child >= 0 && parent >= 0) {
            // the hinge's axis: across the limb as the clip bends it, on the side a knee or an elbow bends to
            j.hinge = true;
            Pose rest;
            rig.to_model(rig.rest, rest);
            int upper = parent;
            for (const auto& [name, b] : s.body.joints) if (b != bone) for (int p = parent; p >= 0; p = rig.parents[ix(p)]) if (p == b && (upper == parent || p > upper)) upper = b;
            const auto bend = [&](const Pose& m, D3& across, double& straight) {
                const D3 a = unit(wide(sub(m[ix(bone)].t, m[ix(upper)].t)), {0, -1, 0}), b = unit(wide(sub(m[ix(child)].t, m[ix(bone)].t)), {0, -1, 0});
                across = cross(a, b);
                straight = dot(a, b);
            };
            const D3 along = unit(wide(sub(rest[ix(child)].t, rest[ix(bone)].t)), {0, -1, 0}), front = wide(s.body.forward);
            const D3 natural = turn(conj(wide(rest[ix(bone)].r)), unit(cross(along, kind == "lower_leg" ? front * -1 : front), {1, 0, 0}));
            D3 sum = natural * 0.02;
            for (const Pose& m : plain) { D3 across; double straight = 1; bend(m, across, straight); sum = sum + turn(conj(wide(m[ix(bone)].r)), across); }
            j.axis = unit(sum, natural);
            if (dot(j.axis, natural) < 0) j.axis = j.axis * -1;
            double low = 10, high = -10;
            for (int w = 0; w < written; ++w) {
                const int n = w * j.stride, f = std::min(n / s.fine, s.frames - 1), g = std::min(f + 1, s.frames - 1);
                double angle[2];
                for (int e = 0; e < 2; ++e) { const Pose& m = plain[ix(e == 0 ? f : g)]; D3 across; double straight = 1; bend(m, across, straight); angle[e] = dm::atan2(dot(across, turn(wide(m[ix(bone)].r), j.axis)), straight); }
                const double u = static_cast<double>(n - f * s.fine) / static_cast<double>(s.fine);
                j.flex.push_back(angle[0] * (1 - u) + angle[1] * u);
                low = std::min(low, j.flex.back());
                high = std::max(high, j.flex.back());
            }
            j.flex_low = std::min(0.035, low);
            j.flex_high = std::max(2.6, high);
        } else if (k->limit > 0) {
            double most = 0;
            for (const D4& q : j.base) most = std::max(most, size(log_of(conj(wide(rig.rest[ix(bone)].r)) * q)));
            j.limit = std::max(k->limit / kRad, most);
        }
        s.joints.push_back(std::move(j));
    };
    add_joint(s.body.hips, "hips", "hips", true);
    for (std::size_t k = 0; k < s.body.joints.size(); ++k) if (chained[ix(s.body.joints[k].second)] != 0) add_joint(s.body.joints[k].second, s.body.joints[k].first, s.body.kinds[k], false);
    for (std::size_t b = 0; b < rig.size(); ++b) if (chained[b] != 0) s.chain.push_back(static_cast<int>(b));
    // a long clip is solved piece by piece, each over the end of the one before it
    const int last_frame = s.frames - 1, per_piece = std::max(8, static_cast<int>(kPiece / frame + 0.5)), shared = std::max(2, static_cast<int>(kOver / frame + 0.5));
    const bool split = static_cast<double>(clip.duration) > kOnce && last_frame > per_piece;
    const int head = s.loop ? -shared : 0;  // a loop's first piece begins before the seam
    const int pieces = split ? (last_frame - head - shared + per_piece - shared - 1) / (per_piece - shared) : 1;
    const auto begin_of = [&](int k) { return split ? head + static_cast<int>(static_cast<std::int64_t>(last_frame - per_piece - head) * k / (pieces - 1)) : 0; };
    s.model.assign(ix(split ? 1 : s.samples), std::vector<Frame>(rig.size()));
    for (int n = 0; n < s.samples && !split; ++n) s.pose(n);

    // the contacts as goals
    const Skeleton& source_rig = task.source_avatar->skeleton;
    const Body source_body = detail::make_body(*task.source_avatar);
    const ClipBinding bind = bind_clip(clip, source_rig);
    const double metres = settings.places == Places::Kept ? 1.0 : static_cast<double>(task.map.scale);
    Pose foot_rest;
    rig.to_model(rig.rest, foot_rest);
    for (std::size_t c = 0; c < task.contacts.size(); ++c) {
        const Contact& at = task.contacts[c];
        const bool palm = at.part == ContactPart::Palm;
        const Limb *l = s.body.limb(at.limb, palm), *sl = source_body.limb(at.limb, palm);
        if (l == nullptr || sl == nullptr || (!at.on.empty() && carriers[c] < 0)) continue;
        Goal g;
        g.contact = c;
        g.limb = l;
        g.local = wide(palm ? l->palm : at.part == ContactPart::Heel ? l->heel : l->ball);
        g.carrier = carriers[c];
        const bool round = at.from > at.to;
        g.from = round ? 0 : std::clamp(static_cast<int>(static_cast<double>(at.from) / s.step) - 2, 0, s.samples - 1);
        const int span = (round ? s.samples : std::clamp(static_cast<int>(static_cast<double>(at.to) / s.step) + 3, g.from + 1, s.samples)) - g.from;
        g.lap.assign(ix(span), -1);
        g.stood.assign(ix(span), D3{});
        int held = 0;
        D3 mean, own_mean;
        D4 way_sum{0, 0, 0, 0}, first_turn;
        double height = 0;
        std::size_t pair = 0, hand = 0;
        for (std::size_t i = 0; i < task.map.pairs.size(); ++i) { if (task.map.pairs[i].second == g.carrier) pair = i; if (task.map.pairs[i].second == l->end) hand = i; }
        const Vec3 part = palm ? sl->palm : at.part == ContactPart::Heel ? sl->heel : sl->ball;
        // what the load hangs on in the source: a bone between the hand and the thing may turn it
        int thing = g.carrier < 0 ? -1 : task.source_avatar->bone_of(at.on);
        if (thing < 0 && g.carrier >= 0) thing = source_rig.find(at.on);
        if (thing < 0 && g.carrier >= 0) thing = task.map.pairs[pair].first;
        const Vec3 by = [&] { Vec3 v{}; for (const ContactMove& m : settings.moves) if (m.contact == c) v = add(v, m.by); return v; }();
        std::vector<D3> thing_at(ix(span));
        std::vector<D4> thing_turn(ix(span));
        for (int n = g.from, i = 0; i < span; ++n, ++i) {
            const auto t = static_cast<float>(s.seconds(n));
            int lap = 0;
            if (!contact_at(at, t, &lap)) continue;
            g.lap[ix(i)] = static_cast<signed char>(lap);
            Pose local = source_rig.rest, model;
            sample_to_end(clip, bind, t, local);
            source_rig.to_model(local, model);
            const Bone& e = model[ix(sl->end)];
            const D3 p = wide(e.t) + turn(wide(e.r), wide(part));
            if (g.carrier >= 0) {
                const Bone &a = model[ix(task.map.pairs[pair].first)], &b = model[ix(thing)];
                const D4 back = conj(wide(b.r));
                mean = mean + turn(back, p - wide(b.t));
                D4 q = back * wide(e.r);
                if (held == 0) first_turn = q;
                if (q.x * first_turn.x + q.y * first_turn.y + q.z * first_turn.z + q.w * first_turn.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
                way_sum = {way_sum.x + q.x, way_sum.y + q.y, way_sum.z + q.z, way_sum.w + q.w};
                thing_at[ix(i)] = turn(conj(wide(a.r)), wide(b.t) - wide(a.t));
                thing_turn[ix(i)] = conj(wide(a.r)) * wide(b.r);
            } else {
                height += p.y - static_cast<double>(source_body.floor);
                if (settings.places == Places::Kept && !task.own) {
                    const D3 there = turn(wide(task.map.align), p) + (travels || walks ? D3{} : s.way[ix(n)]);
                    g.stood[ix(i)] = lap == 0 ? there : turn(s.lap_turn, there) + s.lap_way;
                } else {
                    if (split) s.pose(n);
                    g.stood[ix(i)] = s.on_ground(s.point(g, n), n, lap);
                }
                own_mean = own_mean + g.stood[ix(i)];
                g.gone = g.gone + (lap == 0 ? s.way[ix(n)] : turn(s.lap_turn, s.way[ix(n)]) + s.lap_way);
            }
            ++held;
        }
        if (held == 0) continue;
        if (g.carrier >= 0) {
            const D3 grip = mean * (1.0 / held);
            const D4 grip_turn = unit(way_sum), into = conj(wide(task.map.target_rest[pair])) * wide(task.map.align) * wide(task.map.source_rest[pair]);
            const D4 onto = conj(conj(wide(task.map.target_rest[hand])) * wide(task.map.align) * wide(task.map.source_rest[hand]));
            for (int i = 0; i < span; ++i) {
                g.offset.push_back(turn(into, thing_at[ix(i)] + turn(thing_turn[ix(i)], grip)) + wide(by));
                g.hold.push_back(unit(into * thing_turn[ix(i)] * grip_turn * onto));
            }
        } else {
            g.want = own_mean * (1.0 / held);
            g.gone = g.gone * (1.0 / held);
            height /= held;
            // a foot near the floor stands on it; a step or a rung keeps its height, in this body's size or in metres
            const bool stands = !palm && height < 0.06 * static_cast<double>(source_body.size);
            g.want.y = static_cast<double>(s.body.floor) + (stands ? 0 : height * (task.own ? 1.0 : metres));
            g.loose = !task.own && settings.places == Places::Moved ? 0.03 * static_cast<double>(s.body.size) : 0;
            g.want = g.want + wide(by);
            g.place = g.want;
            if (!palm) {
                const Bone& flat = foot_rest[ix(l->end)];
                g.across = turn(conj(wide(flat.r)), unit(cross({0, 1, 0}, turn(wide(flat.r), wide(l->ball) - wide(l->heel))), {1, 0, 0}));
                for (int n = g.from; n < g.end(); ++n) { if (split) s.pose(n); g.level.push_back(turn(s.posed(n)[ix(l->end)].r, g.across).y); }
            }
        }
        s.goals.push_back(std::move(g));
    }

    // places that stay: heel and ball of a stance stand as this foot's length lets them
    const auto partners = [&](const Goal& heel, const Goal& ball) {
        if (heel.carrier >= 0 || heel.limb != ball.limb || task.contacts[heel.contact].part != ContactPart::Heel || task.contacts[ball.contact].part != ContactPart::Ball) return false;
        for (int n = std::max(heel.from, ball.from); n < std::min(heel.end(), ball.end()); ++n) if (heel.lap_at(n) >= 0 && heel.lap_at(n) == ball.lap_at(n)) return true;
        return false;
    };
    const auto by_length = [&](Goal& heel, Goal& ball) {
        D3 back, front;
        int both = 0;
        for (int n = std::max(heel.from, ball.from); n < std::min(heel.end(), ball.end()); ++n) if (heel.lap_at(n) >= 0 && heel.lap_at(n) == ball.lap_at(n)) { back = back + heel.stood[ix(n - heel.from)]; front = front + ball.stood[ix(n - ball.from)]; ++both; }
        D3 along = front - back;
        along.y = 0;
        along = unit(along, wide(s.body.forward)) * (size(ball.local - heel.local) / 2);
        const D3 middle = (back + front) * (0.5 / both);
        const double low = heel.want.y, high = ball.want.y;
        heel.want = middle - along;
        ball.want = middle + along;
        heel.want.y = low;
        ball.want.y = high;
    };
    for (Goal& heel : s.goals) for (Goal& ball : s.goals) if (heel.loose <= 0 && ball.loose <= 0 && partners(heel, ball)) {
        by_length(heel, ball);
        for (Goal* g : {&heel, &ball}) {
            const double y = g->want.y;
            for (const ContactMove& m : settings.moves) if (m.contact == g->contact) g->want = g->want + wide(m.by);
            g->want.y = y;
            g->place = g->want;
        }
    }

    // what cannot be met, a place somebody asked for first, else the furthest, first reaches as far as the others let it, then it stands there
    const auto asked = [&](const Goal& g) { return std::any_of(settings.moves.begin(), settings.moves.end(), [&](const ContactMove& m) { return m.contact == g.contact; }); };
    const auto meet = [&](Solver& w) {
        Solver::Held start = w.hold();
        for (int round = 0; round < 8; ++round) {
            w.run();
            std::vector<double> off(w.goals.size(), 0.0);
            double furthest = 0;
            bool by_request = false, reaches = false;
            for (std::size_t k = 0; k < w.goals.size(); ++k) {
                const Goal& g = w.goals[k];
                if (g.ease < 1) { reaches = reaches || !g.given; continue; }
                for (int n = g.from; n < g.end(); ++n) if (g.lap_at(n) >= 0) off[k] = std::max(off[k], size(w.miss(g, n)));
                if (off[k] <= 0.0008) { off[k] = 0; continue; }
                furthest = std::max(furthest, off[k]);
                by_request = by_request || (asked(g) && !g.given);
            }
            if ((furthest <= 0 && !reaches) || round == 7) break;
            if (furthest > 0) {
                std::vector<char> gives(w.goals.size(), 0);
                for (std::size_t k = 0; k < w.goals.size(); ++k) if (off[k] > 0) gives[k] = by_request ? asked(w.goals[k]) && !w.goals[k].given : off[k] >= 0.5 * furthest;
                for (std::size_t a = 0; a < w.goals.size(); ++a) for (std::size_t b = 0; b < w.goals.size(); ++b) if (partners(w.goals[a], w.goals[b]) && (gives[a] != 0 || gives[b] != 0)) gives[a] = gives[b] = 1;
                for (std::size_t k = 0; k < w.goals.size(); ++k) if (gives[k] != 0) w.goals[k].ease = std::min(0.05, 0.001 / std::max(off[k], 0.02));
                w.restore(start);
                continue;
            }
            std::vector<Goal*> planted;
            for (Goal& g : w.goals) {
                if (g.ease >= 1 || g.given) continue;
                D3 sum;
                int held = 0;
                for (int n = g.from; n < g.end(); ++n) {
                    if (g.lap_at(n) < 0) continue;
                    ++held;
                    if (g.carrier >= 0) { sum = sum + turn(conj(w.posed(n)[ix(g.carrier)].r), w.miss(g, n)); continue; }
                    g.stood[ix(n - g.from)] = w.on_ground(w.point(g, n), n, g.lap_at(n));
                    sum = sum + g.stood[ix(n - g.from)];
                }
                g.ease = 1;
                g.given = true;
                if (g.carrier >= 0) { g.shift = sum * (1.0 / held); for (D3& o : g.offset) o = o + g.shift; continue; }
                g.shift = g.place;
                g.want = {sum.x / held, g.want.y, sum.z / held};
                g.loose = 0;
                planted.push_back(&g);
            }
            for (Goal* heel : planted) for (Goal* ball : planted) if (partners(*heel, *ball)) by_length(*heel, *ball);
            w.restore(start);
            for (Goal* g : planted) { g->place = g->want; g->shift = g->want - g->shift; }
            start = w.hold();
        }
    };
    // how far each contact stays off its place, over the samples a solve keeps
    struct Missed { double by = 0, at = 0; std::string cause; };
    std::vector<Missed> missed(task.contacts.size());
    const auto look = [&](const Solver& w, int first, int from, int to) {
        for (const Goal& g : w.goals) {
            double worst = 0;
            int at = 0;
            for (int n = std::max(from, g.from); n < std::min(to, g.end()); ++n) if (g.lap_at(n) >= 0) if (const double m = size(w.lacks(g, n)); m > worst) { worst = m; at = n; }
            if (worst < 0.0008 || worst <= missed[g.contact].by) continue;
            // the limb's length against the way to its place
            int upper = -1, lower = -1;
            for (const Joint& j : w.joints) if (j.below[ix(g.limb->end)] != 0) { if (j.kind == "upper_leg" || j.kind == "upper_arm") upper = j.bone; if (j.kind == "lower_leg" || j.kind == "lower_arm") lower = j.bone; }
            std::string cause = "the other contacts and limits leave it no more room";
            if (upper >= 0 && lower >= 0) {
                const auto& m = w.posed(at);
                const D3 wanted = w.point(g, at) - w.lacks(g, at) - (w.point(g, at) - m[ix(g.limb->end)].t);
                const double reach = size(m[ix(lower)].t - m[ix(upper)].t) + size(m[ix(g.limb->end)].t - m[ix(lower)].t), lacks = size(wanted - m[ix(upper)].t) - reach;
                if (lacks > 0) cause = std::string("the ") + (g.limb->hand ? "arm" : "leg") + " is " + fixed(lacks * 1000, 0) + " mm too short";
            }
            missed[g.contact] = Missed{worst, s.seconds(first + at), std::move(cause)};
        }
    };
    int unknowns = 0, steps = 0;
    const auto count = [&](const Solver& w) { unknowns = std::max(unknowns, w.largest); steps += w.steps; };
    if (split && s.share_free) {
        // the share of the way is the one the fastest piece needs, and the places follow it
        int most = 0;
        double farthest = 0;
        for (int k = 0; k < pieces; ++k) if (const int f = std::max(0, begin_of(k)); size(gone[ix(f + per_piece)] - gone[ix(f)]) > farthest) { farthest = size(gone[ix(f + per_piece)] - gone[ix(f)]); most = f; }
        Solver w = s.piece(most, most + per_piece);
        w.tied_start = w.tied_end = false;
        if (most > 0) std::erase_if(w.goals, [](const Goal& g) { return g.carrier < 0 && std::find(g.lap.begin(), g.lap.end(), 1) != g.lap.end(); });
        const D3 before = w.way.front();
        for (D3& v : w.way) v = v - before;
        for (Goal& g : w.goals) if (g.carrier < 0) { g.want = g.want - before; g.place = g.want; }
        meet(w);
        count(w);
        s.share = w.share;
        s.share_free = false;
        for (Goal& g : s.goals) if (g.carrier < 0) { g.want = g.want + g.gone * (s.share - 1); g.place = g.want; }
    }
    for (int k = 0; k < pieces && split; ++k) {
        const int first = begin_of(k), keeps = (k + 1 < pieces ? begin_of(k + 1) - first : per_piece) * s.fine;
        Solver w = s.piece(first, first + per_piece);
        meet(w);
        count(w);
        look(w, first * s.fine, std::max(0, -first * s.fine), keeps + 1);
        s.take(w, first, keeps);
    }
    if (!split) { meet(s); count(s); look(s, 0, 0, s.samples); }
    for (const Goal& g : s.goals) if (const Missed& m = missed[g.contact]; m.by > 0) {
        const std::string name = contact_name(task.contacts[g.contact]);
        remark(SolveRemark::Kind::Contact, name, name + ": " + fixed(m.by * 1000, 1) + " mm off at " + fixed(m.at, 2) + " s, " + m.cause, m.at, m.by);
    }

    // the curves: a limb at every sample, the rest at the clip's own frames
    const auto curve_of = [&](int bone) -> BoneCurves& {
        const std::string& name = rig.names[ix(bone)];
        for (BoneCurves& b : out.bones) if (b.bone == name) return b;
        out.bones.push_back(BoneCurves{});
        out.bones.back().bone = name;
        return out.bones.back();
    };
    const auto turns = [&](BoneCurves& b, const std::vector<D4>& q, double dt) {
        b.has_r = true;
        b.euler = false;
        D4 last = q.front();
        for (Curve& c : b.r) c.keys.clear();
        for (std::size_t k = 0; k < q.size(); ++k) {
            D4 v = q[k];
            if (v.x * last.x + v.y * last.y + v.z * last.z + v.w * last.w < 0) v = {-v.x, -v.y, -v.z, -v.w};
            last = v;
            const auto t = k + 1 == q.size() ? clip.duration : static_cast<float>(dt * static_cast<double>(k));
            const double part[4] = {v.x, v.y, v.z, v.w};
            for (int c = 0; c < 4; ++c) b.r[c].keys.push_back(CurveKey{t, static_cast<float>(part[c]), 0, 0, false});
        }
    };
    const auto places = [&](BoneCurves& b, const std::vector<D3>& p) {
        b.has_t = true;
        for (Curve& c : b.t) c.keys.clear();
        for (std::size_t k = 0; k < p.size(); ++k) for (int c = 0; c < 3; ++c)
            b.t[c].keys.push_back(CurveKey{k + 1 == p.size() ? clip.duration : static_cast<float>(frame * static_cast<double>(k)), static_cast<float>(Solver::part_of(p[k], c)), 0, 0, false});
    };
    // a joint past its limit
    for (const Joint& j : s.joints) {
        double worst = 1 / kRad;
        int at = -1;
        for (std::size_t k = 0; k < j.change.size() && !j.travel; ++k) {
            double over = 0;
            if (j.hinge) { const double f = j.flex[k] + dot(j.change[k], j.axis); over = std::max(f - j.flex_high, j.flex_low - f); }
            else if (j.limit > 0) over = size(log_of(conj(wide(rig.rest[ix(j.bone)].r)) * j.base[k] * exp_of(j.change[k]))) - j.limit;
            if (over > worst) { worst = over; at = static_cast<int>(k); }
        }
        if (at < 0) continue;
        const double when = s.seconds(at * j.stride);
        remark(SolveRemark::Kind::Limit, j.slot, j.slot + ": " + fixed(worst * kRad, 1) + " degrees past its limit at " + fixed(when, 2) + " s", when, worst * kRad);
    }
    constexpr float tight = 0.0001f;
    for (BoneCurves& b : out.bones) if (const int bone = rig.find(b.bone); bone >= 0 && chained[ix(bone)] != 0) b.error = tight;
    for (const Joint& j : s.joints) {
        BoneCurves& b = curve_of(j.bone);
        b.error = tight;
        if (j.travel) {
            std::vector<D3> p;
            for (std::size_t f = 0; f < task.base.size(); ++f) p.push_back(wide(task.base[f][ix(j.bone)].t) + j.change[f]);
            places(b, p);
            continue;
        }
        std::vector<D4> q;
        for (std::size_t k = 0; k < j.change.size(); ++k) q.push_back(unit(j.base[k] * exp_of(j.change[k])));
        if (s.loop && j.bone != task.mover) q.back() = q.front();
        turns(b, q, s.step * static_cast<double>(j.stride));
    }
    if (carries && (travels || bends || settings.places == Places::Kept)) {
        std::vector<D3> p;
        std::vector<D4> q;
        for (std::size_t f = 0; f < task.base.size(); ++f) { p.push_back(wide(task.base[f][ix(task.mover)].t) + stem.in(travels ? gone[f] * s.share : gone[f] - old_way[f])); q.push_back(wide(task.base[f][ix(task.mover)].r)); }
        BoneCurves& b = curve_of(task.mover);
        b.error = tight;
        places(b, p);
        turns(b, q, frame);
    }
    // the twist bones follow the limbs they lie on
    if (!task.map.twists.empty()) {
        std::vector<std::vector<D4>> rolled(task.map.twists.size());
        std::vector<float> rolls;
        const bool keyed = std::any_of(task.map.twists.begin(), task.map.twists.end(), [](const auto& t) { return t.source >= 0; });
        Pose before, model;
        for (int n = 0; n < s.samples; ++n) {
            Pose local = rig.rest;
            const int f = std::min(n / s.fine, s.frames - 1), g = std::min(f + 1, s.frames - 1);
            const auto u = static_cast<float>(static_cast<double>(n - f * s.fine) / static_cast<double>(s.fine));
            for (std::size_t b = 0; b < local.size(); ++b) local[b] = lerp(task.base[ix(f)][b], task.base[ix(g)][b], u);
            if (keyed) { before = local; rig.to_model(before, model); }
            for (const Joint& j : s.joints) { const Frame l = s.local(j.bone, n); local[ix(j.bone)].r = narrow(l.r); local[ix(j.bone)].t = narrow(l.t); }
            detail::roll_twists(task.map, rig, local, &rolls, model, keyed ? &before : nullptr);
            for (std::size_t i = 0; i < rolled.size(); ++i) rolled[i].push_back(wide(local[ix(task.map.twists[i].bone)].r));
        }
        for (std::size_t i = 0; i < rolled.size(); ++i) turns(curve_of(task.map.twists[i].bone), rolled[i], s.step);
    }
    for (BoneCurves& b : out.bones) for (Curve* c : {&b.t[0], &b.t[1], &b.t[2], &b.r[0], &b.r[1], &b.r[2], &b.r[3], &b.s[0], &b.s[1], &b.s[2]}) for (std::size_t k = 0; k + 1 < c->keys.size(); ++k) {
        const float dt = c->keys[k + 1].time - c->keys[k].time, slope = dt > 0 ? (c->keys[k + 1].value - c->keys[k].value) / dt : 0;
        c->keys[k].out_slope = slope;
        c->keys[k + 1].in_slope = slope;
    }
    out.sample_rate = static_cast<float>(1 / s.step);
    // a rate rounded up would give the packed clip one frame too many
    while (std::ceil(out.duration * out.sample_rate - 1e-4f) > static_cast<float>(s.samples - 1)) out.sample_rate = std::nextafter(out.sample_rate, 0.0f);
    set_contacts(out.markers, task.contacts, clip.duration, s.loop);
    report.way = static_cast<float>(s.share);
    report.rate = out.sample_rate;
    report.unknowns = unknowns;
    report.steps = steps;
    return out;
}

// the contacts of a clip in the names of the rig it goes to
std::vector<Contact> contacts_for(const Clip& clip, const Avatar& source, const Avatar& target, const Retarget& map) {
    std::vector<Contact> out = clip_contacts(clip, source);
    for (Contact& c : out) {
        if (c.on.empty() || target.bone_of(c.on) >= 0 || target.skeleton.find(c.on) >= 0) continue;
        int bone = source.bone_of(c.on);
        if (bone < 0) bone = source.skeleton.find(c.on);
        for (bool found = false; bone >= 0 && !found; bone = source.skeleton.parents[ix(bone)])
            for (const auto& [a, b] : map.pairs) if (a == bone && !found) for (const SlotBinding& slot : target.map) if (target.skeleton.find(slot.bone) == b) { c.on = slot.slot; found = true; break; }
    }
    return out;
}

void judge(SolveReport& report, const Clip& before, const ClipSource& after, const Avatar& avatar, const std::vector<Contact>& contacts, const Clip& source, const Avatar& source_avatar, const SolveSettings& settings) {
    const Clip is = compress(after);
    report.before = check_clip({&before, &avatar}, contacts, {&source, &source_avatar});
    report.after = check_clip({&is, &avatar}, contacts, {&source, &source_avatar});
    for (const JointCheck& j : report.after.joints) {
        const float share = j.source > 0 ? j.turn / std::max(j.source, 30.0f) : 0;
        if (share <= settings.turn_limit * 1.005f) continue;
        report.remarks.push_back(SolveRemark{SolveRemark::Kind::Turn, j.slot, j.slot + " turns " + fixed(static_cast<double>(share), 2) + " times as fast as in the source, at " + fixed(static_cast<double>(j.at), 2) + " s", j.at, share});
    }
    for (const ContactCheck& c : report.after.contacts) {
        const std::string name = contact_name(c.contact);
        const auto said = std::find_if(report.remarks.begin(), report.remarks.end(), [&](const SolveRemark& r) { return r.name == name; });
        if (!(c.slip > 0.001f) || (said != report.remarks.end() && (said->kind != SolveRemark::Kind::Slip || said->amount >= c.slip))) continue;
        SolveRemark r{SolveRemark::Kind::Slip, name, name + ": slips " + fixed(static_cast<double>(c.slip) * 1000, 1) + " mm from " + fixed(static_cast<double>(c.contact.from), 2) + " s on", c.contact.from, c.slip};
        if (said != report.remarks.end()) *said = std::move(r); else report.remarks.push_back(std::move(r));
    }
    if (report.after.below > 0.001f) report.remarks.push_back(SolveRemark{SolveRemark::Kind::Floor, "floor", fixed(static_cast<double>(report.after.below) * 1000, 1) + " mm of a foot stay in the floor at " + fixed(static_cast<double>(report.after.below_at), 2) + " s", report.after.below_at, report.after.below});
}
}  // namespace

ClipSource carry_clip(const Clip& clip, const Avatar& source, const Avatar& target, const SolveSettings& settings, SolveReport& report) {
    report = SolveReport{};
    Task task;
    task.source = &clip;
    task.source_avatar = &source;
    task.map = detail::clip_retarget(clip, source, target);
    task.out = bake_retargeted(clip, source, target);
    const Clip plain = compress(task.out);
    task.contacts = contacts_for(clip, source, target, task.map);
    if (!settings.solve) {
        report.before = report.after = check_clip({&plain, &target}, task.contacts, {&clip, &source});
        report.rate = task.out.sample_rate;
        return task.out;
    }
    const Skeleton& rig = target.skeleton;
    task.base.assign(std::max<std::size_t>(clip.frames, 1), rig.rest);
    for (const BoneCurves& b : task.out.bones) {
        const auto bone = ix(rig.find(b.bone));
        for (std::size_t f = 0; f < task.base.size(); ++f) {
            if (b.has_r && f < b.r[0].keys.size()) task.base[f][bone].r = qnormalize(Quat{b.r[0].keys[f].value, b.r[1].keys[f].value, b.r[2].keys[f].value, b.r[3].keys[f].value});
            if (b.has_t && f < b.t[0].keys.size()) task.base[f][bone].t = Vec3{b.t[0].keys[f].value, b.t[1].keys[f].value, b.t[2].keys[f].value};
        }
    }
    // a foot turns with the source's sole, both rigs standing flat at rest
    const ClipBinding bind = bind_clip(clip, source.skeleton);
    const Body body = detail::make_body(target), from = detail::make_body(source);
    Pose source_rest, target_rest;
    source.skeleton.to_model(source.skeleton.rest, source_rest);
    rig.to_model(rig.rest, target_rest);
    for (std::size_t f = 0; f < task.base.size(); ++f) {
        Pose local = source.skeleton.rest, model, here;
        sample_to_end(clip, bind, clip.frames > 1 ? clip.duration * static_cast<float>(f) / static_cast<float>(clip.frames - 1) : 0.0f, local);
        source.skeleton.to_model(local, model);
        for (const Limb& l : body.limbs) {
            const Limb* s = l.hand ? nullptr : from.limb(l.id, false);
            if (s == nullptr) continue;
            const Quat turned = qmul(qmul(task.map.align, qmul(model[ix(s->end)].r, qconj(source_rest[ix(s->end)].r))), qconj(task.map.align));
            rig.to_model(task.base[f], here);
            const int up = rig.parents[ix(l.end)];
            task.base[f][ix(l.end)].r = qnormalize(qmul(qconj(up >= 0 ? here[ix(up)].r : Quat{}), qmul(turned, target_rest[ix(l.end)].r)));
            if (l.toes < 0) continue;
            if (s->toes < 0) { task.base[f][ix(l.toes)].r = rig.rest[ix(l.toes)].r; continue; }
            const Quat toes = qmul(qmul(task.map.align, qmul(model[ix(s->toes)].r, qconj(source_rest[ix(s->toes)].r))), qconj(task.map.align));
            rig.to_model(task.base[f], here);
            task.base[f][ix(l.toes)].r = qnormalize(qmul(qconj(here[ix(rig.parents[ix(l.toes)])].r), qmul(toes, target_rest[ix(l.toes)].r)));
        }
    }
    const ClipCheck ground = check_clip({&clip, &source}, task.contacts);
    const float metres = settings.places == Places::Kept ? 1.0f : task.map.scale;
    task.ground = qrotate(task.map.align, mul(ground.ground, metres));
    task.mover = rig.find(task.out.root_bone);
    if (const Stem stem = stem_of(rig, task.base.front(), task.out.bones, task.mover, body.hips); settings.places == Places::Kept && stem.there && task.map.scale > 0) {
        const D3 first = wide(task.base.front()[ix(task.mover)].t);
        for (Pose& p : task.base) {
            D3 way = stem.out(wide(p[ix(task.mover)].t) - first);
            way = {way.x / static_cast<double>(task.map.scale), way.y, way.z / static_cast<double>(task.map.scale)};
            p[ix(task.mover)].t = narrow(first + stem.in(way));
        }
    }
    ClipSource out = solve(task, target, settings, report);
    judge(report, plain, out, target, task.contacts, clip, source, settings);
    return out;
}

ClipSource solve_clip(const Clip& clip, const Avatar& avatar, const SolveSettings& settings, SolveReport& report) {
    report = SolveReport{};
    Task task;
    task.source = &clip;
    task.source_avatar = &avatar;
    task.own = true;
    task.map = detail::clip_retarget(clip, avatar, avatar);
    task.contacts = contacts_for(clip, avatar, avatar, task.map);
    ClipSource& out = task.out;
    out.name = clip.name;
    out.duration = clip.duration;
    out.sample_rate = clip.sample_rate;
    out.events = clip.events;
    out.markers = clip.markers;
    out.warp = clip.warp;
    out.settings = clip.settings;
    out.root_bone = clip.root_bone;
    const ClipBinding bind = bind_clip(clip, avatar.skeleton);
    task.base.assign(std::max<std::size_t>(clip.frames, 1), avatar.skeleton.rest);
    const auto time = [&](std::size_t f) { return clip.frames > 1 ? clip.duration * static_cast<float>(f) / static_cast<float>(clip.frames - 1) : 0.0f; };
    for (std::size_t f = 0; f < task.base.size(); ++f) sample_to_end(clip, bind, time(f), task.base[f]);
    // the bones the rig lacks, each by itself
    Skeleton others;
    std::vector<int> other(clip.bones.size(), -1);
    for (std::size_t b = 0; b < clip.bones.size(); ++b) if (bind.bones[b] < 0) { other[b] = static_cast<int>(others.names.size()); others.names.push_back(clip.bones[b]); others.parents.push_back(-1); others.rest.push_back(Bone{}); }
    const ClipBinding other_bind = bind_clip(clip, others);
    std::vector<Pose> beside(others.names.empty() ? 0 : task.base.size(), others.rest);
    for (std::size_t f = 0; f < beside.size(); ++f) sample_to_end(clip, other_bind, time(f), beside[f]);
    // the clip's own tracks as they are, for what the solve does not touch
    for (const Track& t : clip.tracks) {
        if (t.bone >= bind.bones.size()) continue;
        const bool rigged = bind.bones[t.bone] >= 0;
        const int bone = rigged ? bind.bones[t.bone] : other[t.bone];
        auto b = std::find_if(out.bones.begin(), out.bones.end(), [&](const BoneCurves& c) { return c.bone == clip.bones[t.bone]; });
        if (b == out.bones.end()) { out.bones.push_back(BoneCurves{}); b = out.bones.end() - 1; b->bone = clip.bones[t.bone]; }
        (t.kind == 0 ? b->has_t : t.kind == 1 ? b->has_r : b->has_s) = true;
        for (std::size_t f = 0; f < task.base.size(); ++f) {
            const Bone& at = (rigged ? task.base : beside)[f][ix(bone)];
            const float v[4] = {t.kind == 0 ? at.t.x : t.kind == 1 ? at.r.x : at.s.x, t.kind == 0 ? at.t.y : t.kind == 1 ? at.r.y : at.s.y, t.kind == 0 ? at.t.z : t.kind == 1 ? at.r.z : at.s.z, at.r.w};
            for (int c = 0; c < (t.kind == 1 ? 4 : 3); ++c) (t.kind == 0 ? b->t[c] : t.kind == 1 ? b->r[c] : b->s[c]).keys.push_back(CurveKey{time(f), v[c], 0, 0, false});
        }
    }
    for (std::size_t p = 0; p < clip.properties.size(); ++p) {
        PropertyCurve c;
        c.path = clip.properties[p].path;
        for (std::size_t f = 0; f < task.base.size(); ++f) c.curve.keys.push_back(CurveKey{time(f), sample_property(clip, p, time(f)), 0, 0, false});
        for (std::size_t k = 0; k + 1 < c.curve.keys.size(); ++k) c.curve.keys[k].out_slope = c.curve.keys[k + 1].in_slope = (c.curve.keys[k + 1].value - c.curve.keys[k].value) / (c.curve.keys[k + 1].time - c.curve.keys[k].time);
        out.properties.push_back(std::move(c));
    }
    task.ground = check_clip({&clip, &avatar}, task.contacts).ground;
    task.mover = avatar.skeleton.find(clip.root_bone);
    ClipSource done = solve(task, avatar, settings, report);
    judge(report, clip, done, avatar, task.contacts, clip, avatar, settings);
    return done;
}

void import_contacts(assets::ModelContacts mode, const Skeleton& rig, std::string_view profile, ClipSource& clip) {
    const Profile* p = builtin_profile(profile.empty() ? "humanoid" : profile);
    if (mode == assets::ModelContacts::Off || p == nullptr) return;
    const Avatar avatar = auto_map(rig, *p);
    Clip packed = compress(clip, Compression{}, &rig);
    if (!has_contact_markers(packed.markers)) set_contacts(clip.markers, find_contacts(packed, avatar), clip.duration, clip.settings.loop);
    if (mode != assets::ModelContacts::Solve || !has_contact_markers(clip.markers)) return;
    packed.markers = clip.markers;
    if (packed.frames < 2) return;  // a pose has nothing to keep
    SolveReport report;
    ClipSource solved = solve_clip(packed, avatar, SolveSettings{}, report);
    solved.sample_rate = clip.sample_rate;
    solved.sample_rate_source = clip.sample_rate_source;
    solved.time_precision = clip.time_precision;
    if (std::none_of(report.remarks.begin(), report.remarks.end(), [](const SolveRemark& r) { return r.kind == SolveRemark::Kind::Clip; })) clip = std::move(solved);
    for (const SolveRemark& r : report.remarks) core::emit(core::Severity::Warning, "animation", "clip " + clip.name + ": " + r.text);
}

Value report_to_json(const SolveReport& r) {
    Array remarks;
    for (const SolveRemark& m : r.remarks) {
        Object o;
        constexpr const char* kinds[] = {"contact", "turn", "floor", "unknown", "slip", "limit", "clip"};
        o.emplace_back("kind", Value(kinds[static_cast<std::size_t>(m.kind)]));
        o.emplace_back("name", Value(m.name));
        o.emplace_back("at", Value(static_cast<double>(m.at)));
        o.emplace_back("text", Value(m.text));
        remarks.emplace_back(std::move(o));
    }
    Object o;
    o.emplace_back("met", Value(r.met()));
    o.emplace_back("way", Value(static_cast<double>(r.way)));
    o.emplace_back("sample_rate", Value(static_cast<double>(r.rate)));
    o.emplace_back("before", check_to_json(r.before));
    o.emplace_back("after", check_to_json(r.after));
    o.emplace_back("remarks", Value(std::move(remarks)));
    return Value(std::move(o));
}
}  // namespace jage::animation

JAGE_FP_STRICT_END
