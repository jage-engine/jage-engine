// The meshes and records of a river's falls (manual 37, "Waterfalls").
#include "fall_render.hpp"

#include <algorithm>
#include <cmath>

#include "fall_rock.hpp"
#include "flow_asset.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"

namespace jage::water::detail {
namespace {
using V3 = core::Vec3d;
constexpr double kColumn = 0.5;             // metres a column of the sheet
constexpr std::uint32_t kMostColumns = 128, kSheetLayers = 3;
V3 operator+(V3 a, V3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
double dot(V3 a, V3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 unit(V3 a, V3 otherwise) noexcept { const double l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); return l > 1e-9 ? a * (1.0 / l) : otherwise; }
float narrow(double v) noexcept { return static_cast<float>(v); }

// smooth noise in 0 to 1 along a line, by its whole cells
double smoothly(double from, double to, double x) noexcept { const double t = std::clamp((x - from) / (to - from), 0.0, 1.0); return t * t * (3 - 2 * t); }
double line_noise(double x, std::uint64_t seed) noexcept {
    const auto at = [seed](std::int64_t cell) { return static_cast<double>(core::xxh64(&cell, sizeof cell, seed) >> 40) / 16777216.0; };
    const double cell = std::floor(x), t = x - cell, s = t * t * (3 - 2 * t);
    const auto i = static_cast<std::int64_t>(cell);
    return at(i) + (at(i + 1) - at(i)) * s;
}
}  // namespace

// side_room of water_fall_shapes.slang
double side_room(double apart) noexcept { return 0.06 + std::min((0.12 + 0.28 * apart) * apart, 1.5); }
// how fast its sides are drawn apart, and how far they are after a time in the air
constexpr double kFans = 0.42, kMostFanned = 3;
double fanned(double seconds) noexcept { return std::min(0.5 * kFans * seconds * seconds, kMostFanned); }
double sheet_closed(const Fall& fall) noexcept { return std::min(0.25, 0.6 * fall.seconds); }

std::vector<std::vector<spline::Frame>> river_reaches(const RiverFalls& falls, const scene::Transform& t) {
    std::vector<std::vector<spline::Frame>> out;
    const std::optional<RiverPlace> place = river_place(t);
    if (!place) return out;
    const double scale = place->scale;
    std::vector<spline::Frame> reach;
    std::size_t next = 0;
    const auto take = [&](std::size_t end) { for (; next < std::min(end, falls.rings.size()); ++next) reach.push_back(falls.rings[next].frame); };
    const auto close = [&] {
        if (reach.size() > 1) out.push_back(std::move(reach));
        reach.clear();
    };
    for (const Fall& f : falls.falls) {
        take(std::size_t{f.lip_ring} + 1);
        const spline::Frame lip = falls.rings[f.lip_ring].frame;
        const V3 aside = place->into(f.edge) * (1 / scale) - lip.position;
        for (std::size_t i = 1; i < f.path.size() && !reach.empty(); ++i) {
            const FallStep& step = f.path[i];
            spline::Frame frame;
            // the ripples run on over the edge at the river's own pace
            frame.distance = lip.distance + f.launch * step.seconds / scale;
            frame.position = place->into(step.position) * (1 / scale) - aside;
            frame.tangent = unit(place->back(step.velocity), lip.tangent);
            frame.binormal = unit(place->back(step.across), lip.binormal);
            frame.normal = cross(frame.binormal, frame.tangent);
            reach.push_back(frame);
            if (step.seconds >= sheet_closed(f)) break;
        }
        close();
        next = std::max<std::size_t>(next, f.foot_ring);
    }
    take(falls.rings.size());
    close();
    return out;
}

namespace {
void put(FallMesh& m, const renderer::GpuVertex& v) {
    m.lo = {std::min(m.lo.x, v.px), std::min(m.lo.y, v.py), std::min(m.lo.z, v.pz)};
    m.hi = {std::max(m.hi.x, v.px), std::max(m.hi.y, v.py), std::max(m.hi.z, v.pz)};
    m.vertices.push_back(v);
}
// One stretch of water that leaves its beginning between two places across: each column goes its own way down the rock.
struct Stretch { std::uint32_t layer = 0; double from = 0, to = 0, down = 0, launch = 0, clings = 0; bool drops = false; double aside = 0; bool wide = true; };
// Water over the stones of the edge: how high it stands there, before it falls
double bump(double x, double seconds, double closed, std::uint64_t seed) noexcept {
    const double t = std::clamp(seconds / std::max(closed, 1e-3), 0.0, 1.4) / 1.4, rises = 4 * t * (1 - t);
    return rises * rises * (0.11 * line_noise(x / 0.55, seed ^ 0xB0u) + 0.05 * line_noise(x / 0.41, seed ^ 0xB1u) - 0.05);
}
void put_stretch(FallMesh& m, const Fall& f, const RockFace& face, const Stretch& s, std::vector<Ledge>* struck) {
    constexpr std::uint32_t kRows = 112;
    const double closed = sheet_closed(f), span = s.to - s.from, middle = 0.5 * (s.from + s.to);
    const std::uint32_t columns = std::clamp(core::saturate_cast<std::uint32_t>(std::ceil(span / 0.22)), 4u, kMostColumns), stride = columns + 1;
    const std::uint64_t seed = core::xxh64(&f.seed, sizeof f.seed, 0xFA11 + s.layer), first_seed = core::xxh64(&f.seed, sizeof f.seed, 0xFA11);
    std::vector<WaterWay> ways;
    for (std::uint32_t k = 0; k < stride; ++k) {
        const double x = s.from + span * k / columns, launch = s.launch * (0.94 + 0.22 * line_noise(x / 1.3, seed));
        ways.push_back(water_way(f, face, {x, s.down, launch, s.aside, s.wide ? kFans * (x - middle) / (0.5 * span) : 0.0, s.clings, s.drops}, closed, seed, struck));
        if (ways.back().steps.size() < 2) return;
    }
    const std::uint32_t first = static_cast<std::uint32_t>(m.vertices.size());
    const double deep = f.pool == FallPool::Sea ? 1.5 : f.pool != FallPool::None ? 0.2 : 0.0;
    const auto step_at = [&](std::uint32_t column, std::uint32_t row) {
        const std::vector<WaterWay::Step>& steps = ways[column].steps;
        const double at = static_cast<double>(steps.size() - 1) * row / (kRows - 1), t = at - std::floor(at);
        const std::size_t i = std::min(core::saturate_cast<std::size_t>(std::floor(at)), steps.size() - 2);
        WaterWay::Step a = steps[i];
        const WaterWay::Step& b = steps[i + 1];
        const double u = i + 1 == steps.size() - 1 && row + 1 == kRows ? 1.0 : t;
        for (double WaterWay::Step::*q : {&WaterWay::Step::seconds, &WaterWay::Step::across, &WaterWay::Step::down, &WaterWay::Step::out, &WaterWay::Step::v_across, &WaterWay::Step::v_down, &WaterWay::Step::v_out, &WaterWay::Step::torn}) a.*q += (b.*q - a.*q) * u;
        if (row + 1 == kRows) a.down = f.height + deep;
        return a;
    };
    // how far a column lies from water it has lost: a slot has sides of threads, as the sheet itself
    const double apart_at = span / columns;
    std::vector<double> lost(stride);
    const auto between = [&](const WaterWay::Step& q, const WaterWay::Step& w) {
        // across their common way, for a column a ledge held up a moment follows beside the other; loose water spreads by itself
        const V3 d{q.across - w.across, q.down - w.down, q.out - w.out}, way = unit({q.v_across + w.v_across, q.v_down + w.v_down, q.v_out + w.v_out}, {0, 1, 0});
        const double ahead = dot(d, way), spread = 1 + 0.2 * std::clamp(std::min(q.seconds, w.seconds) - closed, 0.0, 2.4);
        return smoothly(3.0, 1.8, std::sqrt(std::max(0.0, dot(d, d) - ahead * ahead)) / (apart_at * spread));
    };
    const auto measure = [&](std::uint32_t row) {
        std::fill(lost.begin(), lost.end(), 1e3);
        WaterWay::Step was = step_at(0, row);
        for (std::uint32_t k = 1; k < stride; ++k) {
            const WaterWay::Step is = step_at(k, row);
            const double holds = between(was, is), open = holds / (1 - holds + 1e-6);
            lost[k] = std::min({lost[k], lost[k - 1] + apart_at, open});
            lost[k - 1] = std::min(lost[k - 1], open);
            was = is;
        }
        for (std::uint32_t k = columns; k > 0; --k) lost[k - 1] = std::min(lost[k - 1], lost[k] + apart_at);
    };
    for (std::uint32_t row = 0; row < kRows; ++row) {
        measure(row);
        for (std::uint32_t k = 0; k < stride; ++k) {
            const WaterWay::Step a = step_at(k, row), l = step_at(k > 0 ? k - 1 : k, row), r = step_at(k < columns ? k + 1 : k, row);
            const V3 p = f.edge + f.across * a.across + f.along * a.out - f.up * (a.down - bump(a.across, a.seconds, closed, first_seed)), v = f.across * a.v_across + f.along * a.v_out - f.up * a.v_down;
            const double speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
            const V3 way = unit(v, f.up * -1), beside = unit(f.across * (r.across - l.across) + f.along * (r.out - l.out), f.across), out_way = unit(cross(beside, way), f.along);
            const double x = s.from + span * k / columns, was = span / columns * (k > 0 && k < columns ? 2 : 1), is = std::hypot(r.across - l.across, r.out - l.out);
            renderer::GpuVertex g{};
            g.px = narrow(p.x); g.py = narrow(p.y); g.pz = narrow(p.z);
            g.nx = narrow(out_way.x); g.ny = narrow(out_way.y); g.nz = narrow(out_way.z);
            g.tx = narrow(way.x); g.ty = narrow(way.y); g.tz = narrow(way.z); g.tw = narrow(std::min(a.torn, 60.0));
            g.u0 = narrow(x); g.v0 = narrow(a.seconds);
            // its last thread lies side_room beyond its side
            g.u1 = narrow(speed); g.v1 = narrow(std::min(0.5 * span - std::fabs(x - middle), 2.5 * lost[k]) - side_room(std::max(0.0, a.seconds - closed)));
            // as much thinner as it has spread
            const auto dense = core::saturate_cast<std::uint32_t>(std::clamp(was / std::max(is, 1e-3), 0.0, 2.0) * 127.5);
            // columns that go apart are two waters with nothing between them
            const auto held = core::saturate_cast<std::uint32_t>(255 * std::min(k > 0 ? between(a, l) : 1.0, k < columns ? between(r, a) : 1.0) + 0.5);
            g.color = (held << 24u) | (dense << 16u) | (s.layer << 8u) | (a.air ? 0xFFu : 0u);
            put(m, g);
        }
    }
    for (std::uint32_t r = 0; r + 1 < kRows; ++r)
        for (std::uint32_t k = 0; k < columns; ++k) {
            const std::uint32_t a = first + r * stride + k, b = a + stride;
            if (((m.vertices[a].color | m.vertices[a + 1].color | m.vertices[b].color | m.vertices[b + 1].color) >> 24u) == 0) continue;
            m.indices.insert(m.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
        }
}
FallMesh rock_sheet(const Fall& f, const RockFace& face, std::array<Ledge, 4>& ledges, bool single) {
    FallMesh m;
    m.lo = {1e30f, 1e30f, 1e30f};
    m.hi = {-1e30f, -1e30f, -1e30f};
    std::vector<Ledge> struck;
    const double half = 0.5 * f.width;
    const std::uint64_t seed = core::xxh64(&f.seed, sizeof f.seed, 0x51DE);
    // thin runs beside it: they leave its sides at the edge and keep to the rock
    for (std::uint64_t n = 0; !single && n < 4; ++n) {
        const auto pick = [&](std::uint64_t q) { const std::uint64_t own[2] = {n, q}; return static_cast<double>(core::xxh64(own, sizeof own, seed) >> 40) / 16777216.0; };
        const double side = n % 2 == 0 ? 1.0 : -1.0, wide = 0.25 + 0.3 * pick(1), at = side * (half - 0.5 * wide - 0.05);
        put_stretch(m, f, face, {3, at - 0.5 * wide, at + 0.5 * wide, 0, 0.35 * f.launch, 1, false, side * (0.25 + 0.7 * pick(2)), false}, nullptr);
    }
    // the water that keeps to the rock, the fall, what flies ahead of it: farthest first
    if (!single) put_stretch(m, f, face, {0, -half, half, 0, 0.8 * f.launch, 0.9, true}, nullptr);
    put_stretch(m, f, face, {1, -half, half, 0, f.launch, 0.15}, &struck);
    if (!single) put_stretch(m, f, face, {2, -half, half, 0, 1.15 * f.launch, 0, true}, nullptr);
    ledges = strongest(struck);
    return m;
}
}  // namespace

FallMesh sheet_mesh(const Fall& f, const RockFace* face, std::array<Ledge, 4>* ledges, bool single) {
    std::array<Ledge, 4> met{};
    // a fall that turns on its way has no one face
    if (face != nullptr && f.path.size() > 1 && dot(f.path.back().across, f.across) > 0.95) {
        FallMesh over = rock_sheet(f, *face, met, single);
        if (ledges != nullptr) *ledges = met;
        return over;
    }
    if (ledges != nullptr) *ledges = met;
    FallMesh m;
    std::vector<FallStep> rows = f.path;
    if (rows.size() < 2) return m;
    if (f.pool != FallPool::None) {
        // under the lowest its pool's surface goes
        FallStep under = rows.back();
        const V3 way = unit(under.velocity, f.up * -1);
        const double deep = f.pool == FallPool::Sea ? 1.5 : 0.2;
        const double run = deep / std::max(0.2, -dot(way, f.up));
        under.position = under.position + way * run;
        under.seconds += run / std::max(0.5, f.impact);
        rows.push_back(under);
    }
    double wide = 0;
    for (const FallStep& row : rows) wide = std::max(wide, row.width);
    const double closed = sheet_closed(f), whole = whole_until(f);
    const std::uint32_t columns = std::clamp(core::saturate_cast<std::uint32_t>(std::ceil((wide + 1) / kColumn)), 4u, kMostColumns), stride = columns + 1;
    const std::uint64_t seed = core::xxh64(&f.seed, sizeof f.seed, 0xFA11);
    const std::uint32_t layers = single ? 1u : kSheetLayers;
    m.vertices.reserve(layers * rows.size() * stride);
    m.lo = {1e30f, 1e30f, 1e30f};
    m.hi = {-1e30f, -1e30f, -1e30f};
    // the water that keeps to the rock, the fall, what flies ahead of it: farthest first
    for (std::uint32_t layer = single ? 1u : 0u; layer < (single ? 2u : kSheetLayers); ++layer) {
        const std::uint32_t first = static_cast<std::uint32_t>(m.vertices.size());
        const FallStep* before = nullptr;
        double speed = 0, seconds = 0;
        for (const FallStep& row : rows) {
            const V3 way = unit(row.velocity, f.up * -1), out_way = unit(cross(row.across, way), f.up);
            const double own = std::sqrt(row.velocity.x * row.velocity.x + row.velocity.y * row.velocity.y + row.velocity.z * row.velocity.z), fallen = dot(f.edge - row.position, f.up);
            if (before != nullptr && layer != 1 && row.air && fallen > whole) {
                // single drops: the air holds them at their own fastest speed, so the clumps overtake them
                const V3 gone = row.position - before->position;
                const double run = std::sqrt(gone.x * gone.x + gone.y * gone.y + gone.z * gone.z), end = kDropSpeed * kDropSpeed * std::max(-dot(way, f.up), 0.05), was = speed;
                speed = std::sqrt(end + (speed * speed - end) * std::exp(-2 * 9.81 * run / (kDropSpeed * kDropSpeed)));
                seconds += 2 * run / std::max(speed + was, 0.1);
            } else {
                seconds += before != nullptr ? row.seconds - before->seconds : 0.0;
                speed = own;
            }
            before = &row;
            const V3 level = unit(cross(f.up, row.across), f.along);
            const double apart = std::max(0.0, row.loose - closed), open = 1 + 2 * fanned(std::max(0.0, seconds - closed)) / std::max(row.width, 0.5), half = 0.5 * row.width + side_room(std::max(0.0, seconds - closed)) / open;
            const double ahead = layer == 0 ? -std::min(0.05 + 0.4 * f.launch * apart, 0.9) : layer == 2 ? std::min(0.3 * f.launch * apart, 1.5) : 0.0;
            for (std::uint32_t k = 0; k < stride; ++k) {
                const double x = half * (2.0 * k / columns - 1);
                // the edge gives some of the water more way than the rest
                const double more = f.launch * (0.22 * line_noise(x / 1.3, seed + layer) - 0.06) * apart;
                const V3 p = row.position + row.across * (x * open) + level * (ahead * std::min(1.0, 4 * apart) + more) + f.up * bump(x, seconds, closed, seed);
                renderer::GpuVertex v{};
                v.px = narrow(p.x); v.py = narrow(p.y); v.pz = narrow(p.z);
                v.nx = narrow(out_way.x); v.ny = narrow(out_way.y); v.nz = narrow(out_way.z);
                v.tx = narrow(way.x); v.ty = narrow(way.y); v.tz = narrow(way.z); v.tw = 0;
                v.u0 = narrow(x); v.v0 = narrow(seconds);
                v.u1 = narrow(speed); v.v1 = narrow((0.5 * row.width - std::fabs(x)) * open);
                v.color = 0xFF000000u | (core::saturate_cast<std::uint32_t>(127.5 / open + 0.5) << 16u) | (layer << 8u) | (row.air ? 0xFFu : 0u);
                put(m, v);
            }
        }
        for (std::uint32_t r = 0; r + 1 < rows.size(); ++r)
            for (std::uint32_t k = 0; k < columns; ++k) {
                const std::uint32_t a = first + r * stride + k, b = a + stride;
                m.indices.insert(m.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
            }
    }
    return m;
}

std::uint64_t sheet_key(const Fall& f, const RockFace* face) noexcept {
    // five centimetres of a pool that rises or sinks: the sheet goes on deeper than that under its surface
    const std::uint64_t own[3] = {f.way, core::saturate_cast<std::uint64_t>(f.height * 20), face != nullptr ? face->key : 0};
    return core::xxh64(own, sizeof own, 0x5EE7);
}

// cloud_height of water_fall_shapes.slang
double cloud_height(const Fall& f) noexcept { return std::min(0.8 * std::pow(std::max(f.discharge * f.height, 0.0), 0.88), 40.0); }

float pool_reach(const Fall& f) noexcept { return narrow(std::clamp(2.4 * std::pow(f.discharge * f.height, 0.55), 0.8, 25.0)); }
float carried_foam(const Fall& f, const core::Vec3d& drift) noexcept {
    const double flow = std::sqrt(drift.x * drift.x + drift.z * drift.z);
    return f.pool == FallPool::None || flow < 0.05 ? 0.0f : narrow(std::min(18 * flow, 30.0));
}

FallMesh fall_box() {
    FallMesh m;
    m.lo = {-1, -1, -1};
    m.hi = {1, 1, 1};
    for (std::uint32_t k = 0; k < 8; ++k) {
        renderer::GpuVertex v{};
        v.px = (k & 1u) != 0 ? 1.0f : -1.0f; v.py = (k & 2u) != 0 ? 1.0f : -1.0f; v.pz = (k & 4u) != 0 ? 1.0f : -1.0f;
        v.ny = 1; v.tw = 1; v.color = 0xFFFFFFFFu;
        m.vertices.push_back(v);
    }
    // counter-clockwise from outside in the frame the shader places it in: across, up, along
    m.indices = {0, 6, 4, 0, 2, 6, 1, 7, 3, 1, 5, 7, 0, 5, 1, 0, 4, 5, 2, 7, 6, 2, 3, 7, 0, 3, 2, 0, 1, 3, 4, 7, 5, 4, 6, 7};
    return m;
}

namespace {
constexpr std::uint32_t kSmall[3] = {20, 8, 3}, kMiddle[3] = {48, 12, 4};
constexpr std::uint32_t kFull[3][3] = {{40, 20, 8}, {96, 40, 16}, {180, 72, 32}};
}  // namespace

FallDetail fall_detail(float pixels, std::uint32_t tier) noexcept {
    FallDetail d;
    d.middle = narrow(smoothly(160, 300, static_cast<double>(pixels)));
    d.near = narrow(smoothly(400, 620, static_cast<double>(pixels)));
    d.mesh = tier * 3 + (d.near > 0 ? 2u : d.middle > 0 ? 1u : 0u);
    constexpr std::uint32_t kNear[3] = {112, 28, 8};
    for (std::size_t k = 0; k < 3; ++k) {
        const auto full = kFull[tier][k], close = std::min(full, kNear[k]), middle = std::min(close, kMiddle[k]);
        d.count[k] = d.near > 0 ? close : d.middle > 0 ? middle : kSmall[k];
        const float active = static_cast<float>(kSmall[k]) + d.middle * static_cast<float>(middle - kSmall[k]) + d.near * static_cast<float>(close - middle);
        d.weight[k] = static_cast<float>(full) / active;
    }
    return d;
}

FallMesh fall_pieces(const FallDetail& detail) {
    FallMesh m;
    m.lo = {-1, -1, 0};
    m.hi = {1, 1, 0};
    // Tangents to the unit disc at 45 degrees. The centre carries the light inside the cloud.
    constexpr float t = 0.41421357f;
    constexpr float rim[8][2] = {{-1, -t}, {-t, -1}, {t, -1}, {1, -t}, {1, t}, {t, 1}, {-t, 1}, {-1, t}};
    for (std::uint32_t kind = 3; kind-- > 0;)
        for (std::uint32_t q = 0; q < detail.count[kind]; ++q) {
            const auto first = static_cast<std::uint32_t>(m.vertices.size());
            renderer::GpuVertex v{};
            v.ny = 1; v.tw = 1; v.color = 0xFFFFFFFFu;
            v.u0 = static_cast<float>(q);
            v.v0 = q < kSmall[kind] ? 0.0f : q < kMiddle[kind] ? 1.0f : 2.0f;
            v.u1 = static_cast<float>(kind);
            m.vertices.push_back(v);
            for (std::uint32_t k = 0; k < 8; ++k) {
                v.px = rim[k][0]; v.py = rim[k][1];
                m.vertices.push_back(v);
                m.indices.insert(m.indices.end(), {first, first + k + 1, first + (k + 1) % 8 + 1});
            }
        }
    return m;
}

renderer::GpuWaterFall fall_record(const Fall& f, const core::Vec3d& drift, const renderer::WaterSurfaceProperties& river, std::uint64_t entity, std::uint32_t index, const std::array<Ledge, 4>& ledges) noexcept {
    renderer::GpuWaterFall g{};
    const auto colour = [](float (&to)[3], const schema::Color& from, float gain) { to[0] = from.r * gain; to[1] = from.g * gain; to[2] = from.b * gain; };
    colour(g.deep_color, river.deep_color, 1);
    colour(g.scatter_color, river.scatter_color, river.scatter);
    colour(g.shallow_color, river.shallow_color, 1);
    colour(g.foam_color, river.foam_color, river.foam_color.a);
    g.roughness = river.roughness; g.clarity = river.clarity; g.refraction = river.refraction;
    g.edge[0] = narrow(f.edge.x); g.edge[1] = narrow(f.edge.y); g.edge[2] = narrow(f.edge.z);
    g.landing[0] = narrow(f.landing.x); g.landing[1] = narrow(f.landing.y); g.landing[2] = narrow(f.landing.z);
    g.width = narrow(f.width); g.width_foot = narrow(f.width_foot + 1.4 * fanned(std::max(0.0, f.seconds - sheet_closed(f))));
    g.along[0] = narrow(f.along.x); g.along[1] = narrow(f.along.z);
    g.launch = narrow(f.launch); g.seconds = narrow(f.seconds); g.impact = narrow(f.impact);
    g.discharge = narrow(f.discharge); g.breaks = narrow(f.breaks); g.closed = narrow(sheet_closed(f));
    g.foam = narrow(f.foam); g.spray = narrow(f.spray); g.mist = narrow(f.mist); g.wet = narrow(f.wet);
    // as far as what the water brings down stirs its pool
    g.reach = pool_reach(f);
    g.wave = f.pool == FallPool::Sea ? 3.0f : 0.6f;
    const std::uint64_t own[2] = {entity, index};
    g.seed = static_cast<float>(core::xxh64(own, sizeof own, 0x5EED) & 4095u);
    g.pool = f.pool == FallPool::None ? 0.0f : 1.0f;
    const V3 across = f.path.empty() ? f.across : f.path.back().across;
    g.drift[0] = narrow(drift.x); g.drift[1] = narrow(drift.z);
    g.across[0] = narrow(across.x); g.across[1] = narrow(across.z);
    for (std::size_t i = 0; i < ledges.size(); ++i) {
        g.ledges[i][0] = narrow(ledges[i].across); g.ledges[i][1] = narrow(ledges[i].down);
        g.ledges[i][2] = narrow(ledges[i].out); g.ledges[i][3] = narrow(ledges[i].hit);
    }
    g.carried = carried_foam(f, drift);
    return g;
}

}  // namespace jage::water::detail
