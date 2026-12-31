// Waterfalls (manual 37, "Waterfalls"): the water's path over a river's steep stretch, kept per river until something it hangs on changes.
#include "jage/water/fall.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/scene/components.hpp"
#include "jage/spline/steep.hpp"
#include "jage/water/dry.hpp"
#include "flow_asset.hpp"

using WaterFall = jage::water::WaterFall;
JAGE_COMPONENT_IMPL(WaterFall, 1) {
    b.client_chunk();
    b.doc("the waterfalls of the river on this entity: a fall is there wherever the river's Spline drops steeply, this component sets it (manual 37, Waterfalls)");
    JAGE_FIELD(falls).doc("off: a steep stretch stays the plain ribbon");
    JAGE_FIELD(water).doc("per control point: gain on the water that goes over the edge, linear between the points; empty: 1 everywhere");
    JAGE_FIELD(strands).doc("per control point: how far the falling water breaks up, 0 a closed sheet, 1 threads; empty: 0.5 everywhere");
    JAGE_FIELD(foam).range(0, 4).doc("foam where the water arrives; 0 none");
    JAGE_FIELD(spray).range(0, 4).doc("drops thrown up at the foot; 0 none");
    JAGE_FIELD(mist).range(0, 4).doc("mist that rises at the foot and drifts with the wind; 0 none");
    JAGE_FIELD(wet).range(0, 4).doc("wet rock beside and behind the fall; 0 none");
    JAGE_FIELD(sound).doc("the entity's AudioSource plays from the foot of its nearest fall, by the fall's power");
}

namespace jage::water {
namespace {

using V3 = core::Vec3d;
constexpr double kGravity = 9.81, kStep = 1.0 / 60.0;
constexpr double kSlowest = 0.2;           // m/s: still water over an edge
constexpr double kChuteSpeed = 12;         // m/s water reaches on a plumb rock face
constexpr double kOutlet = 2;              // metres below the river's end water is looked for
constexpr double kRockSpacing = 0.25;
constexpr std::size_t kRockSamples = 2400, kMostSteps = 7200, kMostRows = 160;

V3 operator+(V3 a, V3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
double dot(V3 a, V3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
// Metres a sheet of `discharge` m2/s falls before it has come apart: six times its 0.32nd power (Horeni), here by roots every machine takes alike
double whole_for(double discharge, double strands) noexcept {
    const double fourth = std::sqrt(std::sqrt(discharge)), sixteenth = std::sqrt(std::sqrt(fourth));
    return 6 * fourth * sixteenth * std::clamp((1 - strands) / std::max(strands, 1e-3), 0.25, 40.0);
}
double length(V3 a) noexcept { return std::sqrt(dot(a, a)); }
V3 unit(V3 a, V3 otherwise) noexcept { const double l = length(a); return l > 1e-9 ? a * (1.0 / l) : otherwise; }
V3 level(V3 a, V3 otherwise) noexcept { a.y = 0; return length(a) > 0.05 ? unit(a, otherwise) : otherwise; }
V3 right_of(V3 along) noexcept { return {-along.z, 0, along.x}; }
double smooth(double lo, double hi, double v) noexcept { const double t = std::clamp((v - lo) / (hi - lo), 0.0, 1.0); return t * t * (3 - 2 * t); }
V3 wide(Vec3 v) noexcept { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }

template <class T> std::uint64_t mix(std::uint64_t h, const T& v) noexcept { return core::xxh64(&v, sizeof v, h); }
template <class List> std::uint64_t mix_list(std::uint64_t h, const List& list) noexcept { return mix(list.empty() ? h : core::xxh64(list.data(), list.size() * sizeof(*list.data()), h), static_cast<std::uint64_t>(list.size())); }

// A tilt of two degrees is still upright: a moved origin leaves one in every body, a degree for 111 km
constexpr double kTilt = 0.000304586;  // the squared sine of half of it
std::optional<core::geo::Mat3d> upright(const schema::Quat& q) noexcept {
    const double x = static_cast<double>(q.x), y = static_cast<double>(q.y), z = static_cast<double>(q.z), w = static_cast<double>(q.w), l = x * x + y * y + z * z + w * w;
    if (!(l > 0) || !(x * x + z * z <= kTilt * l)) return std::nullopt;
    return core::geo::Mat3d{{(w * w + x * x - y * y - z * z) / l, 2 * (x * y - w * z) / l, 2 * (x * z + w * y) / l,
                             2 * (x * y + w * z) / l, (w * w - x * x + y * y - z * z) / l, 2 * (y * z - w * x) / l,
                             2 * (x * z - w * y) / l, 2 * (y * z + w * x) / l, (w * w - x * x - y * y + z * z) / l}};
}

struct Box {
    V3 lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
    void grow(V3 p) noexcept { lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)}; hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)}; }
    [[nodiscard]] bool meets(const Box& o) const noexcept {
        constexpr double kRoom = 0.01;  // for floats far from the origin
        return lo.x <= o.hi.x + kRoom && hi.x >= o.lo.x - kRoom && lo.y <= o.hi.y + kRoom && hi.y >= o.lo.y - kRoom && lo.z <= o.hi.z + kRoom && hi.z >= o.lo.z - kRoom;
    }
};

// A lake's top in the world: its middle, its axes and up, half its sides.
struct LakeTop { ecs::Entity entity; V3 at{}, x{}, z{}, up{}; double half_x = 0, half_z = 0; Box box; std::shared_ptr<const LakeShape> outline{}; };
struct Sea { ecs::Entity entity{}; double level = 0; std::shared_ptr<const DryVolumes> dry; };
struct Around { std::vector<LakeTop> lakes; std::optional<Sea> sea; };

Around around_of(ecs::World& world, std::span<const detail::WaterRow> rows) {
    Around a;
    for (const detail::WaterRow& row : rows) {
        const scene::Transform& t = row.transform;
        const std::optional<core::geo::Mat3d> turn = row.water.kind == WaterKind::Lake ? upright(t.rotation) : std::nullopt;
        if (!turn) continue;
        LakeTop l;
        l.entity = row.entity;
        l.x = core::geo::mul(*turn, V3{1, 0, 0});
        l.z = core::geo::mul(*turn, V3{0, 0, 1});
        l.up = core::geo::mul(*turn, V3{0, 1, 0});
        l.at = wide(t.position) + l.up * (static_cast<double>(row.water.size.y) * 0.5 * std::fabs(static_cast<double>(t.scale.y)));
        l.half_x = std::fabs(static_cast<double>(row.water.size.x * t.scale.x)) * 0.5;
        l.half_z = std::fabs(static_cast<double>(row.water.size.z * t.scale.z)) * 0.5;
        l.outline = row.outline;
        if (l.outline) {
            for (const auto& edge : l.outline->edges)
                l.box.grow(l.at + l.x * (double(edge.a.x) * double(t.scale.x)) + l.z * (double(edge.a.y) * double(t.scale.z)));
        } else for (int k = 0; k < 4; ++k) l.box.grow(l.at + l.x * ((k & 1) != 0 ? l.half_x : -l.half_x) + l.z * ((k & 2) != 0 ? l.half_z : -l.half_z));
        a.lakes.push_back(l);
    }
    std::sort(a.lakes.begin(), a.lakes.end(), [](const LakeTop& x, const LakeTop& y) { return x.entity.id() < y.entity.id(); });
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Ocean>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r) && (!a.sea || v.entities()[r].id() < a.sea->entity.id())) a.sea = Sea{v.entities()[r], 0, {}};
    if (a.sea) {
        if (const scene::Transform* t = world.get_read<scene::Transform>(a.sea->entity)) a.sea->level = static_cast<double>(t->position.y);
        a.sea->dry = detail::dry_for_channels(world, detail::sea_channels(world, rows));
    }
    return a;
}

bool sea_meets(const Around& around, const Box& reach) noexcept { return around.sea && around.sea->level >= reach.lo.y - 0.01 && around.sea->level <= reach.hi.y + 0.01; }
// Of the dry volumes in a box: their poses, and with a shape of a field the set of fields
std::uint64_t dry_key(const DryVolumes& dry, const Box& reach) noexcept {
    std::uint64_t h = 0;
    for (std::size_t i = 0; i < dry.volumes.size(); ++i) {
        const DryVolumes::Volume& v = dry.volumes[i];
        if (!reach.meets({wide(v.lo), wide(v.hi)})) continue;
        h = mix(mix(mix(h, v.entity.id()), v.lo), v.hi);
        const DryVolumes::Record& r = dry.records[i];
        for (const auto& row : r.m)
            for (int k = 0; k < 3; ++k) h = mix(h, row[k]);
        h = mix(h, r.shape);
        if (r.field != 0) h = mix(h, dry.field_generation);
    }
    return h;
}

// The water a flight can meet, in the river's own frame: a level each, a lake's with its sides, the sea's without.
struct Still { ecs::Entity entity; FallPool kind = FallPool::Lake; V3 at{}, x{}, z{}, up{}; double half_x = 0, half_z = 0; const LakeShape* outline = nullptr; };
struct Waters {
    std::vector<Still> levels;
    const Sea* sea = nullptr;
    const detail::RiverPlace* place = nullptr;
    [[nodiscard]] bool holds(const Still& s, V3 p) const {
        if (s.outline) return s.outline->covers(dot(p - s.at, s.x) / double(s.outline->scale.x), dot(p - s.at, s.z) / double(s.outline->scale.y));
        if (s.kind == FallPool::Lake) return std::fabs(dot(p - s.at, s.x)) <= s.half_x && std::fabs(dot(p - s.at, s.z)) <= s.half_z;
        const V3 q = place->out(p);
        return !sea->dry || !sea->dry->sea_dry({static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z)}, static_cast<float>(sea->level));
    }
};
Waters waters_in(const Around& around, const Box& reach, const detail::RiverPlace& place) {
    Waters w;
    w.place = &place;
    for (const LakeTop& l : around.lakes)
        if (l.box.meets(reach)) w.levels.push_back({l.entity, FallPool::Lake, place.into(l.at), place.back(l.x), place.back(l.z), place.back(l.up), l.half_x, l.half_z, l.outline.get()});
    if (sea_meets(around, reach)) {
        w.sea = &*around.sea;
        w.levels.push_back({w.sea->entity, FallPool::Sea, place.into({place.at.x, w.sea->level, place.at.z}), {}, {}, place.back({0, 1, 0}), 0, 0});
    }
    return w;
}

struct Pool { FallPool kind = FallPool::None; ecs::Entity body{}; V3 at{}, flow{}; double fraction = 1; };
// the still water a step from `a` down to `b` goes through first
std::optional<Pool> water_between(const Waters& waters, V3 a, V3 b) {
    std::optional<Pool> found;
    for (const Still& s : waters.levels) {
        const auto over = [&s](V3 p) { return dot(p - s.at, s.up) / s.up.y; };
        const double from = over(a), to = over(b);
        if (!(from > 1e-3) || !(to <= 0)) continue;
        const double f = from / (from - to);
        V3 at = a + (b - a) * f;
        at.y -= over(at);
        if ((found && f >= found->fraction) || !waters.holds(s, at)) continue;
        found = Pool{s.kind, s.entity, at, {}, f};
    }
    return found;
}

// The water line from the edge on, as a line of points in the river's own frame: its space in metres, upright as the river is.
struct Rock {
    std::vector<double> distance, run;  // the river's arc length, metres along the line
    std::vector<V3> at;
    [[nodiscard]] std::size_t legs() const noexcept { return at.size() - 1; }
    [[nodiscard]] V3 way(std::size_t leg) const noexcept { return unit(at[leg + 1] - at[leg], {0, -1, 0}); }
    // the leg `u` metres along lies on
    [[nodiscard]] std::size_t leg(double u) const noexcept {
        const auto it = std::upper_bound(run.begin(), run.end(), u);
        return std::min<std::size_t>(it == run.begin() ? 0 : static_cast<std::size_t>(it - run.begin()) - 1, legs() - 1);
    }
    // the way there, turning evenly from the middle of one leg to the next's unless the rock has an edge between them
    [[nodiscard]] V3 way_at(double u) const noexcept {
        const std::size_t i = leg(u);
        const V3 here = way(i);
        const double span = run[i + 1] - run[i], t = span > 0 ? std::clamp((u - run[i]) / span, 0.0, 1.0) - 0.5 : 0.0;
        const std::size_t j = t < 0 ? (i > 0 ? i - 1 : i) : std::min(i + 1, legs() - 1);
        const V3 there = way(j);
        return dot(here, there) < kEdge ? here : unit(here * (1 - std::fabs(t)) + there * std::fabs(t), here);
    }
    [[nodiscard]] V3 place(double u) const noexcept {
        const std::size_t i = leg(u);
        const double span = run[i + 1] - run[i];
        return at[i] + (at[i + 1] - at[i]) * (span > 0 ? std::clamp((u - run[i]) / span, 0.0, 1.0) : 0.0);
    }
    [[nodiscard]] double distance_at(double u) const noexcept {
        const std::size_t i = leg(u);
        const double span = run[i + 1] - run[i];
        return distance[i] + (distance[i + 1] - distance[i]) * (span > 0 ? std::clamp((u - run[i]) / span, 0.0, 1.0) : 0.0);
    }
    static constexpr double kEdge = 0.77;  // the cosine of 40 degrees: a corner water always leaves
};

// It begins half a metre up the river, so the edge itself is a corner of it.
constexpr double kLead = 0.5;
Rock rock_of(const spline::Curve& curve, const spline::LevelLine& line, const spline::SteepStretch& steep, double end, double scale, V3 along) {
    Rock rock;
    const double lip = steep.lip;
    const std::size_t n = static_cast<std::size_t>(std::clamp((end - lip) * scale / kRockSpacing, 8.0, static_cast<double>(kRockSamples)));
    const auto add = [&](double d, bool after) {
        const V3 p = curve.evaluate(d).position;
        const V3 q = V3{p.x, line.height(d, p.y, after), p.z} * scale;
        const double step = rock.at.empty() ? 0.0 : length(q - rock.at.back());
        if (!rock.at.empty() && !(step > 1e-6)) return;
        rock.run.push_back(rock.at.empty() ? 0.0 : rock.run.back() + step);
        rock.distance.push_back(d);
        rock.at.push_back(q);
    };
    add(lip, false);
    rock.at.insert(rock.at.begin(), rock.at.front() - along * kLead);
    rock.distance.insert(rock.distance.begin(), lip);
    rock.run = {0, kLead};
    if (steep.wall) {
        // a wall's face in pieces, so the nearest place on it is near
        const V3 p = curve.evaluate(lip).position;
        const double drop = (steep.top - steep.bottom) * scale;
        const std::size_t pieces = static_cast<std::size_t>(std::clamp(drop / kRockSpacing, 1.0, 800.0));
        for (std::size_t k = 1; k <= pieces; ++k) {
            const V3 q = V3{p.x, steep.top + (steep.bottom - steep.top) * (static_cast<double>(k) / static_cast<double>(pieces)), p.z} * scale;
            rock.run.push_back(rock.run.back() + length(q - rock.at.back()));
            rock.distance.push_back(lip);
            rock.at.push_back(q);
        }
    }
    bool foot = steep.wall;
    for (std::size_t k = 1; k <= n; ++k) {
        const double d = lip + (end - lip) * (static_cast<double>(k) / static_cast<double>(n));
        if (!foot && d >= steep.foot) { add(steep.foot, false); foot = true; }
        if (d > rock.distance.back()) add(d, true);
    }
    return rock;
}

// Water from the edge to the still water it lands in, in steps of a sixtieth of a second.
struct Flight {
    std::vector<FallStep> steps;
    Pool pool;
    Box reach;  // of all places it came to, in the world
    double struck = 0;  // m/s straight onto the rock just above the foot
};
Flight fly(const Rock& rock, const Waters& waters, double foot, double bottom, bool goes_on, double launch, double terminal, V3 along) {
    Flight f;
    const double air_drag = kGravity / (terminal * terminal), rock_drag = kGravity / (kChuteSpeed * kChuteSpeed);
    // the metres along the line the foot lies at
    double foot_run = rock.run.back();
    for (std::size_t i = 0; i < rock.at.size(); ++i)
        if (rock.distance[i] >= foot && rock.at[i].y <= bottom + 0.05) { foot_run = rock.run[i]; break; }
    V3 dir = along, across = right_of(along), p = rock.at[1], v = along * launch, aside{};
    double u = kLead * (1 - 1e-9), speed = launch, seconds = 0, left = 0;
    bool air = false, over = false;  // over: past the river's end
    std::optional<FallStep> landed;  // where it ends if no water lies below
    const auto record = [&](double beside) {
        f.steps.push_back({seconds, beside, p, v, across, 0, 0, air});
        f.reach.grow(waters.place->out(p));
    };
    record(rock.distance.front());
    for (std::size_t step = 0; step < kMostSteps; ++step) {
        const V3 before = p;
        double beside = 0;
        if (!air) {
            const V3 way = rock.way_at(u);
            const double middle = speed + 0.5 * kStep * (kGravity * -way.y - rock_drag * speed * speed);
            const double next = std::max(launch, speed + kStep * (kGravity * -rock.way_at(u + 0.5 * kStep * speed).y - rock_drag * middle * middle));
            const double gone = std::max(middle, kSlowest) * kStep;
            const V3 heading = level(way, dir), up{heading.x * -way.y, std::sqrt(way.x * way.x + way.z * way.z), heading.z * -way.y};
            const std::size_t here = rock.leg(u), there = rock.leg(u + gone);
            bool corner = false;
            for (std::size_t i = here; i < there; ++i) corner = corner || (dot(rock.way(i), rock.way(i + 1)) < Rock::kEdge && dot(rock.way(i + 1), up) < 0);
            // the rock turns away faster than the water falls
            if (corner || dot(rock.way_at(u + gone) - way, up) * next / kStep < -kGravity * up.y - 1e-9) {
                air = true;
                left = seconds;
                dir = heading;
                v = way * std::max(speed, launch);
                f.steps.back().air = true;
            } else {
                speed = next;
                u += gone;
                seconds += kStep;
                aside = aside * (1 - 4 * kStep);
                p = rock.place(u) + aside;
                v = rock.way_at(u) * speed;
                across = unit(across + (right_of(level(v, dir)) - across) * (8 * kStep), across);
                beside = rock.distance_at(u);
            }
        }
        if (air) {
            const V3 pull{0, -kGravity, 0};
            const V3 middle = v + (pull - v * (air_drag * length(v))) * (0.5 * kStep);
            const V3 fallen = p + middle * kStep;
            v = v + (pull - middle * (air_drag * length(middle))) * kStep;
            p = fallen;
            seconds += kStep;
            // the nearest place of the line ahead of where the water left it
            double least = 1e300, at = u;
            for (std::size_t i = rock.leg(u); i < rock.legs(); ++i) {
                const V3 leg = rock.at[i + 1] - rock.at[i];
                const double len2 = dot(leg, leg), t = len2 > 0 ? std::clamp(dot(p - rock.at[i], leg) / len2, 0.0, 1.0) : 0.0;
                const V3 q = p - (rock.at[i] + leg * t);
                if (const double d = dot(q, q); d < least) { least = d; at = rock.run[i] + (rock.run[i + 1] - rock.run[i]) * t; }
            }
            const V3 way = rock.way_at(at), heading = level(way, dir);
            const double flat = std::sqrt(way.x * way.x + way.z * way.z);
            const V3 up = std::fabs(way.y) < 0.5 ? heading * -way.y + V3{0, flat, 0} : dir * -way.y + V3{0, dot(way, dir), 0};
            const V3 q = p - rock.place(at);
            beside = rock.distance_at(at);
            if (!over && seconds - left > 0.05 && dot(q, up) < -0.01) {
                // back on the line: a ledge, a slope or the river below
                air = false;
                u = at;
                if (p.y - bottom < std::max(1.0, 0.15 * (rock.at[1].y - bottom))) f.struck = std::max(f.struck, -dot(v, up));
                speed = std::max(launch, dot(v, way));
                aside = {q.x - up.x * dot(q, up), 0, q.z - up.z * dot(q, up)};
                p = rock.place(u) + aside;
            }
        }
        if (const std::optional<Pool> pool = water_between(waters, before, p)) {
            const double back = kStep * (1 - pool->fraction);
            seconds -= back;
            p = pool->at;
            f.pool = *pool;
            record(beside);
            return f;
        }
        record(beside);
        if (!over && !air && u >= foot_run - 1e-9) {
            if (goes_on) {
                f.pool = Pool{FallPool::River, {}, p, level(rock.way_at(std::min(rock.run.back(), foot_run + 1)), dir) * launch, 1};
                return f;
            }
            // the river ends here: what lies just below still takes the water
            landed = f.steps.back();
            over = air = true;
            left = seconds;
            dir = level(v, dir);
        }
        if (over && p.y < landed->position.y - kOutlet) break;
    }
    if (landed)
        while (f.steps.size() > 2 && f.steps.back().seconds > landed->seconds) f.steps.pop_back();
    return f;
}

double at_point(std::span<const float> list, const spline::Curve& curve, double distance, double otherwise) {
    if (list.empty()) return otherwise;
    const std::size_t n = curve.points().size();
    const auto value = [&](std::size_t i) { return static_cast<double>(list[std::min(i, list.size() - 1)]); };
    for (std::size_t j = 0; j + 1 < n; ++j) {
        const double a = curve.distance_at_segment(j), b = curve.distance_at_segment(j + 1);
        if (distance <= b) return value(j) + (value(j + 1) - value(j)) * (b > a ? std::clamp((distance - a) / (b - a), 0.0, 1.0) : 0.0);
    }
    return value(n - 1);
}

// the river's water across at a distance, right of the curve positive, in the spline's space
std::pair<double, double> banks_at(const spline::Curve& curve, const spline::SplineSweep& sweep, double distance) {
    double lo = -2, hi = 2;
    if (!sweep.profile.empty()) {
        lo = 1e300; hi = -1e300;
        for (const Vec2& v : sweep.profile) { lo = std::min(lo, static_cast<double>(v.x)); hi = std::max(hi, static_cast<double>(v.x)); }
    }
    const double widen = !sweep.widths.empty() && hi > lo ? spline::sweep_width_at(curve, sweep, distance) / (hi - lo) : 1.0;
    return {lo * widen, hi * widen};
}

// `way` tells what the ways hang on; `reach`: the box in the world outside of which no water can meet them
std::shared_ptr<const RiverFalls> solve(const spline::Curve& curve, const spline::LevelLine& line, const spline::SplineSweep& sweep, const detail::WaterRow& row, const WaterFall& set,
                                        const detail::RiverPlace& place, const Around& around, std::uint64_t way, Box& reach) {
    auto out = std::make_shared<RiverFalls>();
    const double end = sweep.end > 0 ? std::min(static_cast<double>(sweep.end), curve.length()) : curve.length(), start = static_cast<double>(sweep.start);
    const std::span<const spline::SteepStretch> steep = line.steep();
    std::vector<double> marks;
    for (std::size_t k = 0; k < steep.size(); ++k) {
        const spline::SteepStretch& s = steep[k];
        if (!(s.lip > start) || !(s.lip < end)) continue;
        Fall f;
        f.lip = s.lip;
        f.foot = std::min(s.foot, end);
        const double farthest = std::min(end, f.foot + 150 / place.scale);
        const double stop = k + 1 < steep.size() ? std::min(farthest, steep[k + 1].lip) : farthest;
        const std::vector<spline::Frame> lip = spline::level_frames(curve, line, std::span<const double>(&s.lip, 1));
        f.along = {lip[0].binormal.z, 0, -lip[0].binormal.x};
        // a curve that runs back on itself round its edge: the way the whole drop goes
        const V3 over = curve.evaluate(std::min(f.foot + 2, end)).position - curve.evaluate(std::max(s.lip - 2, start)).position;
        if (const V3 chord = level(over, f.along); dot(chord, f.along) < 0) f.along = chord;
        f.across = right_of(f.along);
        const Rock rock = rock_of(curve, line, s, std::max(stop, f.foot), place.scale, f.along);
        if (rock.at.size() < 3) continue;
        const auto [lo, hi] = banks_at(curve, sweep, s.lip);
        f.width = (hi - lo) * place.scale;
        // the river's own current at the edge
        const V3 edge = place.out(rock.at[1]), ahead = place.way(f.along);
        Vec3 current{static_cast<float>(ahead.x) * row.water.flow_speed, static_cast<float>(ahead.y) * row.water.flow_speed, static_cast<float>(ahead.z) * row.water.flow_speed};
        detail::apply_current(row, {static_cast<float>(edge.x), static_cast<float>(edge.y), static_cast<float>(edge.z)}, current);
        f.launch = std::max(kSlowest, dot(wide(current), ahead));
        f.strands = std::clamp(at_point({set.strands.data(), set.strands.size()}, curve, s.lip, 0.5), 0.0, 1.0);
        const double water = std::clamp(at_point({set.water.data(), set.water.size()}, curve, s.lip, 1.0), 0.0, 4.0);
        f.discharge = water * f.launch * std::clamp(static_cast<double>(row.water.depth) * 0.25, 0.05, 1.0);
        // the water is kept: as thick as what comes over the edge through its speed
        f.breaks = f.discharge / std::sqrt(f.launch * f.launch + 2 * kGravity * whole_for(f.discharge, f.strands));
        // a clump of twice that thickness, and of less the finer it breaks, against air of 1.2 kg a cubic metre with a sphere's drag
        f.terminal = std::clamp(std::sqrt(42692 * f.breaks) * (1.5 - f.strands), 8.0, 50.0);
        const auto flown = [&](const Waters& waters) { return fly(rock, waters, f.foot, s.bottom * place.scale, (end - f.foot) * place.scale > 0.5, f.launch, f.terminal, f.along); };
        // the whole way without a lake or a sea; one that lies in it ends it there and changes nothing before
        Flight flight = flown({{}, nullptr, &place});
        reach.grow(flight.reach.lo);
        reach.grow(flight.reach.hi);
        if (const Waters waters = waters_in(around, flight.reach, place); !waters.levels.empty()) flight = flown(waters);
        if (flight.steps.size() < 2) continue;
        const V3 aside = f.across * ((lo + hi) * 0.5 * place.scale);
        double width = f.width, loose = 0;
        for (std::size_t i = 0; i < flight.steps.size(); ++i) {
            FallStep& step = flight.steps[i];
            const double past = i > 0 ? step.seconds - flight.steps[i - 1].seconds : 0;
            step.position = step.position + aside;
            // on the rock the banks hold it, in the air it keeps its width
            if (!step.air) {
                const auto [left, right] = banks_at(curve, sweep, std::min(step.distance, end));
                width = (right - left) * place.scale;
                loose *= std::max(0.0, 1 - 4 * past);
            } else {
                loose += past;
            }
            step.width = width;
            step.loose = loose;
        }
        f.width_foot = width;
        f.edge = flight.steps.front().position;
        f.landing = flight.steps.back().position;
        f.seconds = flight.steps.back().seconds;
        f.height = f.edge.y - f.landing.y;
        f.impact = std::max(length(flight.steps.back().velocity), flight.struck);
        if (f.height < 0.5 * spline::kSteepDrop) continue;
        f.pool = flight.pool.kind;
        f.pool_body = f.pool == FallPool::River ? row.entity : flight.pool.body;
        f.drift = flight.pool.flow;
        f.power = 1000 * kGravity * f.discharge * f.width * f.height;
        // what arrives on a metre of the edge, by the fall's height
        const double brought = f.discharge * f.height;
        const auto gain = [](float g) { return std::isfinite(g) ? std::clamp(static_cast<double>(g), 0.0, 4.0) : 0.0; };
        f.foam = gain(set.foam) * smooth(0, 0.7, brought);
        f.spray = gain(set.spray) * smooth(0, 1.6, brought);
        f.mist = gain(set.mist) * smooth(1.5, 10, brought);
        f.wet = gain(set.wet) * std::min(1.0, 2 * water) * smooth(1.5, 7, f.impact);
        // every few steps, and every place the water leaves or meets the rock
        const std::size_t every = std::max<std::size_t>(3, flight.steps.size() / (kMostRows - 32));
        for (std::size_t i = 0; i < flight.steps.size(); ++i) {
            const bool turn = i > 0 && i + 1 < flight.steps.size() && flight.steps[i].air != flight.steps[i + 1].air;
            if (i % every == 0 || i + 1 == flight.steps.size() || (turn && f.path.size() < kMostRows - 2)) f.path.push_back(flight.steps[i]);
        }
        f.way = mix(mix(way, k), f.pool);
        const std::uint64_t own[2] = {row.entity.id(), k};
        f.seed = core::xxh64(own, sizeof own, 0xFA11);
        // into the world
        f.edge = place.out(f.edge);
        f.landing = place.out(f.landing);
        for (V3* d : {&f.along, &f.across, &f.up, &f.drift}) *d = place.way(*d);
        for (FallStep& step : f.path) {
            step.position = place.out(step.position);
            step.velocity = place.way(step.velocity);
            step.across = place.way(step.across);
        }
        marks.push_back(f.lip);
        marks.push_back(f.foot);
        out->falls.push_back(std::move(f));
    }
    if (out->falls.empty()) return nullptr;
    // the river's rings: every metre, the edges and the feet, a wall's place twice
    std::vector<double> at;
    const double first = std::min(start, end);
    const std::size_t n = static_cast<std::size_t>(std::clamp(std::ceil(end - first), 1.0, 65536.0));
    for (std::size_t i = 0; i <= n; ++i) at.push_back(first + (end - first) * (static_cast<double>(i) / static_cast<double>(n)));
    for (const double d : marks) std::erase_if(at, [d](double v) { return std::fabs(v - d) < 1e-9; });
    at.insert(at.end(), marks.begin(), marks.end());
    std::sort(at.begin(), at.end());
    const auto is_wall = [&](double d) { return std::any_of(out->falls.begin(), out->falls.end(), [d](const Fall& f) { return f.lip == d && f.foot == d; }); };
    at.erase(std::unique(at.begin(), at.end(), [&](double a, double b) { return a == b && !is_wall(a); }), at.end());
    const std::vector<spline::Frame> frames = spline::level_frames(curve, line, at);
    out->rings.reserve(frames.size());
    for (const spline::Frame& frame : frames) out->rings.push_back({frame, static_cast<double>(row.water.flow_speed), false});
    for (Fall& f : out->falls) {
        const auto ring_at = [&](double d, bool last) {
            std::size_t found = 0;
            for (std::size_t i = 0; i < at.size(); ++i)
                if (at[i] == d) { found = i; if (!last) break; }
            return static_cast<std::uint32_t>(found);
        };
        f.lip_ring = ring_at(f.lip, false);
        f.foot_ring = std::max(f.lip_ring + 1, ring_at(f.foot, true));
        // water in the air has no surface to float on; on the rock it keeps one at the path's speed
        for (std::uint32_t i = f.lip_ring; i < f.foot_ring && i < out->rings.size(); ++i) {
            const double from = at[i], to = i + 1 < at.size() ? at[i + 1] : from;
            bool in_air = f.lip == f.foot;
            double speed = f.launch;
            for (const FallStep& step : f.path) {
                if (step.distance <= from) speed = length(step.velocity);
                if (step.air && step.distance >= from && step.distance <= to) in_air = true;
            }
            for (std::size_t j = 0; j + 1 < f.path.size() && !in_air; ++j) in_air = f.path[j].air && f.path[j].distance <= from && f.path[j + 1].distance >= to;
            out->rings[i].speed = speed;
            out->rings[i].ends = in_air;
        }
    }
    // the ribbon's rings, and each way until the sheet has taken over, a quarter of a second at most
    std::uint64_t h = way;
    for (const Fall& f : out->falls) {
        h = mix(mix(mix(h, f.lip_ring), f.foot_ring), std::min(f.seconds, 0.5));
        for (const FallStep& step : f.path) {
            h = mix(h, step.seconds);
            if (step.seconds >= 0.25) break;
        }
    }
    for (std::size_t i = 0; i < out->rings.size(); ++i)
        if (out->rings[i].ends) h = mix(h, i);
    out->ribbon = h;
    return out;
}

struct Entry {
    std::uint64_t shape = 0, key = 0, beside = 0, dry_beside = 0;
    spline::LevelLine line;
    Box reach;                              // of the ways, whatever water ends them
    std::shared_ptr<const DryVolumes> dry;  // the index `dry_beside` was read from
    std::shared_ptr<const RiverFalls> falls;
};
struct Table { std::mutex mutex; std::unordered_map<std::uint64_t, Entry> entries; };
struct Tables { std::mutex mutex; std::unordered_map<const ecs::World*, std::unique_ptr<Table>> map; };
Tables& tables() {
    static Tables* t = new Tables;  // never destroyed: a World that outlives the statics still releases
    return *t;
}
Table& table_of(const ecs::World& world) {
    Tables& all = tables();
    const std::lock_guard lock(all.mutex);
    auto& slot = all.map[&world];
    if (!slot) slot = std::make_unique<Table>();
    return *slot;
}
void release(ecs::World& world) {
    Tables& all = tables();
    const std::lock_guard lock(all.mutex);
    all.map.erase(&world);
}
void forget(ecs::World& world, ecs::Entity entity) {
    Tables& all = tables();
    const std::lock_guard lock(all.mutex);
    const auto it = all.map.find(&world);
    if (it == all.map.end()) return;
    const std::lock_guard inner(it->second->mutex);
    it->second->entries.erase(entity.id());
}

std::uint64_t shape_key(const spline::Spline& s, const spline::SplineCorridor* c) noexcept {
    std::uint64_t h = spline::spline_hash(s);
    if (c == nullptr || c->mode != spline::CorridorMode::Carve) return h;
    for (const float v : {c->start, c->end}) h = mix(h, v);
    return mix_list(h, c->drops);
}
// of everything the ways of a river's falls hang on but the water they meet
std::uint64_t way_key(std::uint64_t shape, const spline::SplineSweep& sweep, const detail::WaterRow& row, const WaterFall& set) noexcept {
    std::uint64_t h = mix(shape, spline::sweep_hash(sweep));
    const scene::Transform& t = row.transform;
    for (const float v : {t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w, t.scale.x, row.water.flow_speed, row.water.depth}) h = mix(h, v);
    if (row.flow.data) {
        h = mix(h, row.flow.data->generation);
        for (const double v : {row.flow.shift.x, row.flow.shift.y, row.flow.shift.z}) h = mix(h, v);
    }
    return mix_list(mix_list(h, set.water), set.strands);
}
// Of the water in reach of the ways: the lakes' tops, the sea's level and the volumes it stays out of. A lake's own flow stays out: pool_drift.
std::uint64_t beside_key(const Around& around, Entry& entry) {
    std::uint64_t h = 0;
    for (const LakeTop& l : around.lakes) {
        if (!l.box.meets(entry.reach)) continue;
        h = mix(h, l.entity.id());
        if (l.outline) h = mix(mix(mix(h, l.outline->key), double(l.outline->scale.x)), double(l.outline->scale.y));
        for (const double v : {l.at.x, l.at.y, l.at.z, l.x.x, l.x.y, l.x.z, l.z.x, l.z.y, l.z.z, l.half_x, l.half_z}) h = mix(h, v);
    }
    if (!sea_meets(around, entry.reach)) return h;
    if (entry.dry != around.sea->dry) {
        entry.dry = around.sea->dry;
        entry.dry_beside = entry.dry ? dry_key(*entry.dry, entry.reach) : 0;
    }
    return mix(mix(mix(h, around.sea->entity.id()), around.sea->level), entry.dry_beside);
}

std::shared_ptr<const RiverFalls> falls_for(ecs::World& world, const detail::WaterRow& row, std::optional<Around>& around, std::span<const detail::WaterRow> rows) {
    const ecs::Entity e = row.entity;
    const spline::Spline* s = world.get_read<spline::Spline>(e);
    const spline::SplineSweep* sweep = world.get_read<spline::SplineSweep>(e);
    if (s == nullptr || sweep == nullptr || s->closed || !(row.water.flow_speed >= 0)) return nullptr;
    const WaterFall* own = world.get_read<WaterFall>(e);
    const std::optional<detail::RiverPlace> place = detail::river_place(row.transform);
    if ((own != nullptr && !own->falls) || !place) return nullptr;
    const spline::SplineCorridor* c = world.get_read<spline::SplineCorridor>(e);
    const std::uint64_t shape = shape_key(*s, c);
    const spline::Curve* curve = spline::curve_of(world, e);
    if (curve == nullptr) return nullptr;
    Table& t = table_of(world);
    const std::lock_guard lock(t.mutex);
    Entry& entry = t.entries[e.id()];
    if (entry.shape != shape) {
        entry = {};
        entry.shape = shape;
        entry.line = spline::LevelLine::of(*curve, c != nullptr && c->mode == spline::CorridorMode::Carve ? c : nullptr);
    }
    if (entry.line.empty()) return nullptr;
    if (!around) around = around_of(world, rows);
    const WaterFall plain;
    const WaterFall& set = own != nullptr ? *own : plain;
    std::uint64_t key = way_key(shape, *sweep, row, set);
    const std::uint64_t way = key;
    for (const float v : {set.foam, set.spray, set.mist, set.wet}) key = mix(key, v);
    if (entry.key == key && entry.beside == beside_key(*around, entry)) return entry.falls;
    JAGE_PROFILE_ZONE("water.falls", "water");
    entry.reach = {};
    entry.falls = solve(*curve, entry.line, *sweep, row, set, *place, *around, way, entry.reach);
    entry.key = key;
    entry.dry = nullptr;
    entry.dry_beside = 0;
    entry.beside = beside_key(*around, entry);
    return entry.falls;
}

}  // namespace

void link_fall_component() noexcept {}

std::optional<detail::RiverPlace> detail::river_place(const scene::Transform& t) noexcept {
    const std::optional<core::geo::Mat3d> turn = upright(t.rotation);
    if (!turn || !(t.scale.x > 0) || t.scale.x != t.scale.y || t.scale.x != t.scale.z) return std::nullopt;
    return RiverPlace{wide(t.position), *turn, static_cast<double>(t.scale.x)};
}

core::Vec3d pool_drift(const ecs::World& world, const Fall& fall) {
    if (fall.pool == FallPool::River) return fall.drift;
    const Water* lake = fall.pool == FallPool::Lake && world.alive(fall.pool_body) ? world.get_read<Water>(fall.pool_body) : nullptr;
    const scene::Transform* t = lake != nullptr ? world.get_read<scene::Transform>(fall.pool_body) : nullptr;
    const std::optional<core::geo::Mat3d> turn = t != nullptr ? upright(t->rotation) : std::nullopt;
    return turn ? core::geo::mul(*turn, V3{static_cast<double>(lake->flow.x), 0, static_cast<double>(lake->flow.y)}) : V3{};
}

void detail::read_falls(ecs::World& world, std::span<WaterRow> rows) {
    std::optional<Around> around;
    for (WaterRow& row : rows)
        if (row.water.kind == WaterKind::River) row.falls = falls_for(world, row, around, rows);
}

bool detail::fall_takes(const FlowView& sheet, const RiverFalls& falls, const scene::Transform& transform, std::size_t k) {
    namespace g = core::geo;
    const std::vector<RiverBand>& bands = sheet.data->field.sheet;
    const std::optional<detail::RiverPlace> place = river_place(transform);
    if (k == 0 || k >= bands.size() || !place) return false;
    const auto middle = [](const RiverBand& band) { return (wide(band.left) + wide(band.right)) * 0.5; };
    const auto in_field = [&](V3 p) { return g::add(g::mul(sheet.to_field, p), sheet.shift); };
    if (bands[k].fall > 0) {
        // the bake's own drop: the fall whose edge lies on its lip has it whole
        std::size_t lip = k - 1;
        while (lip > 0 && bands[lip].fall > 0) --lip;
        const V3 at = middle(bands[lip]);
        const double half = 0.5 * length(wide(bands[lip].right) - wide(bands[lip].left));
        return std::any_of(falls.falls.begin(), falls.falls.end(), [&](const Fall& f) {
            const V3 edge = in_field(f.edge);
            const double x = edge.x - at.x, z = edge.z - at.z;
            return std::fabs(edge.y - at.y) <= 1 && x * x + z * z <= std::max(1.0, half * half);
        });
    }
    // no drop in the bake: the pairs that lie whole between a fall's edge and its foot
    constexpr double kSlack = 0.05;
    const V3 a = middle(bands[k - 1]), b = middle(bands[k]);
    return std::any_of(falls.falls.begin(), falls.falls.end(), [&](const Fall& f) {
        if (f.foot_ring >= falls.rings.size()) return false;
        const V3 edge = in_field(f.edge), way = in_field(place->out(falls.rings[f.foot_ring].frame.position * place->scale)) - edge;
        const double span = length(way);
        if (!(span > 0)) return false;
        const V3 along = way * (1 / span);
        const double from = dot(a - edge, along), to = dot(b - edge, along), reach = 0.5 * f.width + 1;
        const V3 aside = (a + b) * 0.5 - edge - along * (0.5 * (from + to));
        return from >= -kSlack && to <= span + kSlack && to > from && dot(aside, aside) <= reach * reach;
    });
}

bool detail::sheet_corners(const FlowView& sheet, const RiverFalls* falls, const scene::Transform& transform, std::size_t k, core::Vec3d (&out)[4]) {
    namespace g = core::geo;
    const std::vector<RiverBand>& bands = sheet.data->field.sheet;
    if (k == 0 || k >= bands.size() || bands[k - 1].depth <= 0 || bands[k].depth <= 0 || (falls != nullptr && fall_takes(sheet, *falls, transform, k))) return false;
    const auto back = g::transpose(sheet.to_field);
    const Vec3 corners[4] = {bands[k - 1].left, bands[k - 1].right, bands[k].left, bands[k].right};
    for (std::size_t i = 0; i < 4; ++i) out[i] = g::mul(back, g::sub(core::Vec3d{static_cast<double>(corners[i].x), static_cast<double>(corners[i].y), static_cast<double>(corners[i].z)}, sheet.shift));
    return true;
}

std::shared_ptr<const RiverFalls> falls_of(ecs::World& world, ecs::Entity river) {
    if (!world.alive(river) || world.get_read<Water>(river) == nullptr) return nullptr;
    if (!world.enabled(river)) return nullptr;
    const auto index = detail::indexed_bodies(world);
    const auto it = index->by_id.find(river.id());
    return it == index->by_id.end() ? nullptr : index->rows[index->rivers[it->second].row].falls;
}

std::vector<std::vector<spline::Frame>> river_stretches(const RiverFalls& falls) {
    std::vector<std::vector<spline::Frame>> out;
    std::vector<spline::Frame> stretch;
    for (const RiverRing& ring : falls.rings) {
        stretch.push_back(ring.frame);
        if (!ring.ends) continue;
        if (stretch.size() > 1) out.push_back(std::move(stretch));
        stretch.clear();
    }
    if (stretch.size() > 1) out.push_back(std::move(stretch));
    return out;
}

FallPlace fall_place(const Fall& fall, Vec3 listener) noexcept {
    const V3 across = fall.path.empty() ? fall.across : fall.path.back().across;
    const double half = 0.5 * fall.width_foot, at = std::clamp(dot(wide(listener) - fall.landing, across), -half, half);
    const V3 p = fall.landing + across * at;
    return {{static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}, static_cast<float>(std::min(1.5, std::sqrt(std::sqrt(fall.power / 1e6)))), static_cast<float>(fall.height)};
}

bool fall_place(ecs::World& world, ecs::Entity river, Vec3 listener, FallPlace& out) {
    const std::shared_ptr<const RiverFalls> all = falls_of(world, river);
    double least = 1e300;
    for (std::size_t k = 0; all != nullptr && k < all->falls.size(); ++k) {
        const FallPlace p = fall_place(all->falls[k], listener);
        const V3 d = wide(p.position) - wide(listener);
        // the one heard loudest: nearer counts as much as stronger
        const double far = dot(d, d) / std::max(1e-3, static_cast<double>(p.loudness * p.loudness));
        if (far < least) { least = far; out = p; }
    }
    return least < 1e300;
}

static const schema::Registration g_fall_hooks{[] {
    ecs::on_world_destroy(&release);
    ecs::on_entity_destroy(&forget);
}};

}  // namespace jage::water
